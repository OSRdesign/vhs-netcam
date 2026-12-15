#include "av.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "args.h"
#include "avproto.h"
#include "cam.h"
#include "config.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "health.h"
#include "lwip/sockets.h"
#include "mic.h"
#include "out.h"
#include "policy.h"
#include "rec.h"
#include "store.h"
#include "sysinfo.h"
#include "wifi.h"

#define BOUNDARY "vhsnetcamframe"
#define EVENT_SLOTS 4
#define EVENT_MAX 240
#define REPORT_EVERY_US 10000000

typedef struct {
    uint64_t pos;
    int64_t t_us;
    uint16_t n;
    bool lost;
    int16_t samples[MIC_BLOCK];
} chunk_t;

typedef struct {
    httpd_req_t *req;
    int fd;
    av_kind_t kind;
    av_params_t p;
    TaskHandle_t task;
    // sound ring (PSRAM), one producer (the microphone task), one consumer
    chunk_t *ring;
    volatile uint32_t head, tail;
    bool have_start;
    uint64_t start_pos;
    volatile bool lost_pending;
    volatile uint32_t audio_dropped;
    rategate_t gate;
} sess_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_busy;
static volatile bool s_stop;
static const char *volatile s_stop_reason;
static sess_t *volatile s_sess;
static char s_events[EVENT_SLOTS][EVENT_MAX];
static volatile uint32_t s_ev_head, s_ev_tail;

// Statistics of the current (or last) stream
static volatile av_kind_t s_kind;
static volatile int64_t s_t0;
static volatile uint32_t s_frames, s_skipped, s_audio_chunks;
static volatile uint64_t s_bytes;
static volatile double s_fps_now, s_mbps_now;
static volatile size_t s_heap_low = SIZE_MAX;
static char s_client[16];

void av_init(void)
{
}

bool av_busy(void)
{
    return s_busy;
}

size_t av_heap_low(void)
{
    return s_heap_low;
}

void av_stop(const char *reason)
{
    if (s_busy) {
        s_stop_reason = reason;
        s_stop = true;
        sess_t *s = s_sess;
        if (s && s->task) {
            xTaskNotifyGive(s->task);
        }
    }
}

void av_event(const char *json)
{
    if (!s_busy || s_kind != AV_KIND_AV) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    if (s_ev_head - s_ev_tail < EVENT_SLOTS) {
        snprintf(s_events[s_ev_head % EVENT_SLOTS], EVENT_MAX, "%s", json);
        s_ev_head++;
    }
    portEXIT_CRITICAL(&s_mux);
    sess_t *s = s_sess;
    if (s && s->task) {
        xTaskNotifyGive(s->task);
    }
}

static bool take_event(char *out)
{
    bool got = false;
    portENTER_CRITICAL(&s_mux);
    if (s_ev_tail != s_ev_head) {
        memcpy(out, s_events[s_ev_tail % EVENT_SLOTS], EVENT_MAX);
        s_ev_tail++;
        got = true;
    }
    portEXIT_CRITICAL(&s_mux);
    return got;
}

// ---- sending ---------------------------------------------------------------

static void heap_sample(void)
{
    size_t h = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (h < s_heap_low) {
        s_heap_low = h;
    }
}

// False when the client is gone or a send blocked for AV_SEND_TIMEOUT_S.
static bool send_all(int fd, const void *buf, size_t n, bool more)
{
    const uint8_t *p = buf;
    while (n > 0) {
        int w = send(fd, p, n, more ? MSG_MORE : 0);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        p += w;
        n -= (size_t)w;
    }
    return true;
}

static av_seq_t s_seq;

static bool send_record(sess_t *s, uint8_t type, uint8_t flags, const void *a, size_t na, const void *b, size_t nb,
                        uint64_t t_us)
{
    uint8_t h[AV_HDR_LEN];
    av_hdr_encode(h, type, flags, (uint32_t)(na + nb), av_seq_take(&s_seq, type), t_us);
    bool ok = send_all(s->fd, h, sizeof(h), na + nb > 0);
    if (ok && na) {
        ok = send_all(s->fd, a, na, nb > 0);
    }
    if (ok && nb) {
        ok = send_all(s->fd, b, nb, false);
    }
    s_bytes += sizeof(h) + na + nb;
    heap_sample();
    return ok;
}

static bool send_json(sess_t *s, uint8_t type, const char *json)
{
    return send_record(s, type, 0, json, strlen(json), NULL, 0, (uint64_t)esp_timer_get_time());
}

// ---- sound -----------------------------------------------------------------

static void audio_sink(const mic_block_t *b, void *ctx)
{
    sess_t *s = ctx;
    if (!s->have_start) {
        s->have_start = true;
        s->start_pos = b->pos;
    }
    uint32_t head = s->head;
    if (head - s->tail >= AV_AUDIO_RING_CHUNKS) {
        // The client is too slow for even the sound: drop, and flag the gap.
        s->audio_dropped++;
        s->lost_pending = true;
        return;
    }
    chunk_t *c = &s->ring[head % AV_AUDIO_RING_CHUNKS];
    size_t n = b->n > MIC_BLOCK ? MIC_BLOCK : b->n;
    memcpy(c->samples, b->samples, n * sizeof(int16_t));
    c->n = (uint16_t)n;
    c->pos = b->pos - s->start_pos;
    c->t_us = b->t_us;
    c->lost = b->lost || s->lost_pending;
    s->lost_pending = false;
    s->head = head + 1;
    xTaskNotifyGive(s->task);
}

static bool send_audio(sess_t *s)
{
    while (s->tail != s->head) {
        chunk_t *c = &s->ring[s->tail % AV_AUDIO_RING_CHUNKS];
        uint8_t pos[8];
        av_put_u64(pos, c->pos);
        if (!send_record(s, AV_PCM, c->lost ? AV_FLAG_LOST : 0, pos, sizeof(pos), c->samples,
                         c->n * sizeof(int16_t), (uint64_t)c->t_us)) {
            return false;
        }
        s->tail++;
        s_audio_chunks++;
    }
    return true;
}

// ---- JSON records ------------------------------------------------------------

static void hello_json(sess_t *s, char *buf, size_t cap)
{
    jw_t w;
    jw_init(&w, buf, cap);
    char name[33];
    store_name(name, sizeof(name));
    cam_status_t cs;
    cam_status(&cs);
    int size = cs.size;
    jw_obj(&w, NULL);
    jw_int(&w, "proto", AV_PROTO_VERSION);
    jw_str(&w, "id", si_id());
    jw_str(&w, "name", name);
    jw_str(&w, "fw", esp_app_get_description()->version);
    jw_str(&w, "sensor", cam_sensor_name());
    jw_str(&w, "boot_id", si_boot_id());
    jw_obj(&w, "video");
    jw_bool(&w, "on", s->p.video);
    if (s->p.video) {
        jw_str(&w, "size", F0_SIZES[size].name);
        jw_int(&w, "w", F0_SIZES[size].w);
        jw_int(&w, "h", F0_SIZES[size].h);
        jw_int(&w, "quality", cs.quality);
        jw_int(&w, "fps_cap", store()->fps_cap);
        jw_num(&w, "fps_max", cam_size_max_fps(size), 1);
        jw_int(&w, "video_bias_us", store()->video_bias_us);
    }
    jw_obj_end(&w);
    jw_obj(&w, "audio");
    jw_bool(&w, "on", s->p.audio);
    if (s->p.audio) {
        jw_int(&w, "rate", mic_rate());
        jw_int(&w, "channels", 1);
        jw_str(&w, "format", "S16LE");
        jw_int(&w, "block", MIC_BLOCK);
    }
    jw_obj_end(&w);
    jw_obj(&w, "clock");
    jw_str(&w, "unit", "us");
    jw_str(&w, "source", "esp_timer");
    jw_int(&w, "now", esp_timer_get_time());
    jw_obj_end(&w);
    jw_obj_end(&w);
    if (!jw_done(&w)) {
        snprintf(buf, cap, "{\"proto\":%d}", AV_PROTO_VERSION);
    }
}

static void stats_json(sess_t *s, char *buf, size_t cap)
{
    jw_t w;
    jw_init(&w, buf, cap);
    cam_status_t cs;
    cam_status(&cs);
    mic_status_t ms;
    mic_status(&ms);
    jw_obj(&w, NULL);
    jw_int(&w, "up", esp_timer_get_time() / 1000000);
    jw_int(&w, "rssi", wifi_rssi());
    jw_int(&w, "frames", s_frames);
    jw_int(&w, "skipped", s_skipped);
    jw_num(&w, "fps", s_fps_now, 2);
    jw_num(&w, "mbps", s_mbps_now, 2);
    jw_str(&w, "camera", cam_state_name(cs.state));
    jw_num(&w, "cam_fps", cs.fps, 2);
    jw_int(&w, "cam_dropped", cs.dropped);
    jw_int(&w, "audio_chunks", s_audio_chunks);
    jw_int(&w, "audio_dropped", s->audio_dropped);
    jw_int(&w, "audio_lost_samples", (long long)ms.lost_samples);
    jw_int(&w, "queue", s->head - s->tail);
    jw_int(&w, "heap_int", (long long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    jw_int(&w, "heap_int_low", (long long)s_heap_low);
    jw_int(&w, "psram", (long long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    jw_num(&w, "temp", si_temp_c(), 1);
    jw_str(&w, "thermal", th_name(health_thermal()));
    jw_bool(&w, "recording", rec_running());
    jw_obj_end(&w);
    if (!jw_done(&w)) {
        snprintf(buf, cap, "{}");
    }
}

// ---- the session task ----------------------------------------------------------

static void emit_line(const char *kind, sess_t *s, double secs, uint32_t frames, uint64_t bytes, const char *reason)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), kind);
    rep_str(&r, "kind", s->kind == AV_KIND_AV ? "av" : "mjpeg");
    cam_status_t cs;
    cam_status(&cs);
    if (s->p.video) {
        rep_str(&r, "size", F0_SIZES[cs.size].name);
        rep_int(&r, "q", cs.quality);
    }
    rep_int(&r, "audio", s->p.audio ? 1 : 0);
    rep_fix(&r, "secs", (esp_timer_get_time() - s_t0) / 1e6, 0);
    rep_fix(&r, "fps", secs > 0 ? frames / secs : 0, 2);
    rep_fix(&r, "mbps", secs > 0 ? bytes * 8.0 / secs / 1e6 : 0, 2);
    rep_fix(&r, "kb_avg", frames ? (double)bytes / 1024.0 / frames : 0, 1);
    rep_int(&r, "skipped", s_skipped);
    rep_int(&r, "cam_drop", cs.dropped);
    rep_int(&r, "cam_bad", cs.bad);
    if (s->p.audio) {
        mic_status_t ms;
        mic_status(&ms);
        rep_int(&r, "a_chunks", s_audio_chunks);
        rep_int(&r, "a_drop", s->audio_dropped);
        rep_int(&r, "a_lost", (long long)ms.lost_samples);
        rep_fix(&r, "dbfs", ms.rms_dbfs, 1);
    }
    rep_int(&r, "rssi", wifi_rssi());
    rep_fix(&r, "temp", si_temp_c(), 1);
    rep_str(&r, "thermal", th_name(health_thermal()));
    rep_int(&r, "heap_int", (long long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));
    rep_int(&r, "heap_int_low", (long long)(s_heap_low / 1024));
    rep_int(&r, "rec", rec_running() ? 1 : 0);
    if (reason) {
        rep_str(&r, "reason", reason);
    }
    out_emit(&r);
}

static bool send_head(sess_t *s)
{
    char head[300];
    int n;
    if (s->kind == AV_KIND_AV) {
        n = snprintf(head, sizeof(head),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/x-vhs-av; version=%d\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\nX-Content-Type-Options: nosniff\r\n\r\n",
                     AV_PROTO_VERSION);
    } else {
        n = snprintf(head, sizeof(head),
                     "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace;boundary=" BOUNDARY "\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\nX-Content-Type-Options: nosniff\r\n\r\n");
    }
    return send_all(s->fd, head, (size_t)n, false);
}

static bool send_mjpeg_part(sess_t *s, const cam_frame_t *f)
{
    char part[200];
    int n = snprintf(part, sizeof(part),
                     "--" BOUNDARY "\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n"
                     "X-Timestamp: %lld.%06lld\r\n\r\n",
                     (unsigned)f->len, (long long)(f->t_us / 1000000), (long long)(f->t_us % 1000000));
    bool ok = send_all(s->fd, part, (size_t)n, true) && send_all(s->fd, f->buf, f->len, true) &&
              send_all(s->fd, "\r\n", 2, false);
    s_bytes += (uint64_t)n + f->len + 2;
    heap_sample();
    return ok;
}

static void sess_task(void *arg)
{
    sess_t *s = arg;
    const char *reason = "stop";
    char json[640];
    s->task = xTaskGetCurrentTaskHandle();
    if (s->p.video) {
        cam_subscribe(s->task);
    }
    av_seq_init(&s_seq);
    s_t0 = esp_timer_get_time();

    int one = 1;
    setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv = {.tv_sec = AV_SEND_TIMEOUT_S, .tv_usec = 0};
    setsockopt(s->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    wifi_stream_active(true);

    bool alive = send_head(s);
    if (alive && s->kind == AV_KIND_AV) {
        hello_json(s, json, sizeof(json));
        alive = send_json(s, AV_HELLO, json);
    }
    if (alive && s->p.audio) {
        mic_add_sink(audio_sink, s);
    }
    {
        char buf[REP_LINE_MAX];
        rep_t r;
        rep_begin(&r, buf, sizeof(buf), "stream_start");
        rep_str(&r, "kind", s->kind == AV_KIND_AV ? "av" : "mjpeg");
        rep_str(&r, "client", s_client);
        cam_status_t cs;
        cam_status(&cs);
        if (s->p.video) {
            rep_str(&r, "size", F0_SIZES[cs.size].name);
            rep_int(&r, "q", cs.quality);
            rep_int(&r, "fps_cap", store()->fps_cap);
        }
        rep_int(&r, "audio", s->p.audio ? 1 : 0);
        si_rep_mem(&r);
        out_emit(&r);
    }

    uint32_t last_seq = 0;
    int64_t next_tick = esp_timer_get_time() + 1000000;
    int64_t next_report = esp_timer_get_time() + REPORT_EVERY_US;
    int64_t win_t0 = esp_timer_get_time();
    uint32_t win_frames = 0;
    uint64_t win_bytes = 0, rep_bytes0 = 0;
    uint32_t rep_frames0 = 0;
    int64_t rep_t0 = win_t0;

    while (alive) {
        if (s_stop) {
            reason = s_stop_reason ? s_stop_reason : "stop";
            break;
        }
        if (s->p.audio && !send_audio(s)) {
            alive = false;
            reason = "client_gone";
            break;
        }
        if (s->kind == AV_KIND_AV && take_event(json)) {
            if (!send_json(s, AV_EVENT, json)) {
                alive = false;
                reason = "client_gone";
                break;
            }
            continue;
        }
        if (s->p.video) {
            cam_frame_t *f = cam_latest(last_seq);
            if (f) {
                if (last_seq && f->seq > last_seq + 1) {
                    s_skipped += f->seq - last_seq - 1;
                }
                last_seq = f->seq;
                if (s->p.fps > 0 && !rg_accept(&s->gate, f->t_us)) {
                    cam_put(f);
                    s_skipped++;
                    continue;
                }
                uint64_t b0 = s_bytes;
                bool ok;
                if (s->kind == AV_KIND_AV) {
                    ok = send_record(s, AV_JPEG, f->flags, f->buf, f->len, NULL, 0, (uint64_t)f->t_us);
                } else {
                    ok = send_mjpeg_part(s, f);
                }
                cam_put(f);
                if (!ok) {
                    alive = false;
                    reason = "client_gone";
                    break;
                }
                s_frames++;
                win_frames++;
                win_bytes += s_bytes - b0;
                continue;   // sound first again, then the next frame
            }
        }
        int64_t now = esp_timer_get_time();
        if (now >= next_tick) {
            double secs = (now - win_t0) / 1e6;
            s_fps_now = secs > 0 ? win_frames / secs : 0;
            s_mbps_now = secs > 0 ? win_bytes * 8.0 / secs / 1e6 : 0;
            win_t0 = now;
            win_frames = 0;
            win_bytes = 0;
            next_tick += 1000000;
            if (next_tick < now) {
                next_tick = now + 1000000;
            }
            if (s->kind == AV_KIND_AV) {
                if (!send_record(s, AV_CLOCK, 0, NULL, 0, NULL, 0, (uint64_t)esp_timer_get_time())) {
                    alive = false;
                    reason = "client_gone";
                    break;
                }
                stats_json(s, json, sizeof(json));
                if (!send_json(s, AV_STATS, json)) {
                    alive = false;
                    reason = "client_gone";
                    break;
                }
            }
        }
        if (now >= next_report) {
            double secs = (now - rep_t0) / 1e6;
            emit_line("stream", s, secs, s_frames - rep_frames0, s_bytes - rep_bytes0, NULL);
            rep_t0 = now;
            rep_frames0 = s_frames;
            rep_bytes0 = s_bytes;
            next_report += REPORT_EVERY_US;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
    }

    if (s->p.audio) {
        mic_remove_sink(audio_sink, s);
    }
    if (alive && s->kind == AV_KIND_AV) {
        snprintf(json, sizeof(json), "{\"reason\":\"%s\"}", reason);
        send_json(s, AV_END, json);
    }
    if (s->p.video) {
        cam_unsubscribe(s->task);
        cam_unuse(CAM_USER_STREAM);
    }
    wifi_stream_active(false);
    double secs = (esp_timer_get_time() - s_t0) / 1e6;
    emit_line("stream_end", s, secs, s_frames, s_bytes, reason);

    shutdown(s->fd, SHUT_RDWR);
    httpd_req_async_handler_complete(s->req);
    heap_caps_free(s->ring);
    portENTER_CRITICAL(&s_mux);
    s_sess = NULL;
    s_ev_head = s_ev_tail = 0;
    portEXIT_CRITICAL(&s_mux);
    free(s);
    s_busy = false;
    vTaskDelete(NULL);
}

static void client_text(httpd_req_t *req, char *out, size_t cap)
{
    snprintf(out, cap, "-");
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    if (getpeername(httpd_req_to_sockfd(req), (struct sockaddr *)&ss, &len) == 0 && ss.ss_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)&ss;
        inet_ntoa_r(in->sin_addr, out, cap);
    }
}

bool av_start(httpd_req_t *req, av_kind_t kind, const av_params_t *p, av_refusal_t *why)
{
    why->status = 0;
    why->code = NULL;
    why->message = NULL;
    portENTER_CRITICAL(&s_mux);
    bool was = s_busy;
    s_busy = true;
    portEXIT_CRITICAL(&s_mux);
    if (was) {
        *why = (av_refusal_t){409, "busy", "Another stream runs (one at a time)."};
        return false;
    }
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < MIN_FREE_INTERNAL) {
        s_busy = false;
        *why = (av_refusal_t){503, "low_memory", "Not enough free internal memory for a stream."};
        return false;
    }
    if (p->video && rec_running()) {
        cam_status_t cs;
        cam_status(&cs);
        if (cs.size > f0_size_find(REC_STREAM_MAX_SIZE)) {
            s_busy = false;
            *why = (av_refusal_t){409, "recording_too_large",
                                  "A recording runs at a size above " REC_STREAM_MAX_SIZE ": no stream beside it."};
            return false;
        }
    }
    sess_t *s = calloc(1, sizeof(*s));
    if (s && p->audio) {
        s->ring = heap_caps_malloc(sizeof(chunk_t) * AV_AUDIO_RING_CHUNKS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s || (p->audio && !s->ring)) {
        free(s);
        s_busy = false;
        *why = (av_refusal_t){503, "no_memory", "No memory for the stream."};
        return false;
    }
    s->kind = kind;
    s->p = *p;
    rg_init(&s->gate, p->fps);
    if (p->audio && !mic_ok()) {
        s->p.audio = false;
    }
    if (p->video) {
        cam_err_t e = cam_use(CAM_USER_STREAM, p->size, p->quality);
        if (e != CAM_OK) {
            heap_caps_free(s->ring);
            free(s);
            s_busy = false;
            if (e == CAM_ERR_SIZE) {
                *why = (av_refusal_t){409, "camera_busy",
                                      "The camera runs at another size or quality for the recording."};
            } else if (e == CAM_ERR_UNSUPPORTED) {
                *why = (av_refusal_t){400, "size_unsupported", "The sensor cannot make this size."};
            } else {
                *why = (av_refusal_t){503, "no_camera", "No camera was found at start."};
            }
            return false;
        }
    }
    client_text(req, s_client, sizeof(s_client));
    if (httpd_req_async_handler_begin(req, &s->req) != ESP_OK) {
        if (p->video) {
            cam_unuse(CAM_USER_STREAM);
        }
        heap_caps_free(s->ring);
        free(s);
        s_busy = false;
        *why = (av_refusal_t){503, "server_busy", "The server has no room for another stream."};
        return false;
    }
    s->fd = httpd_req_to_sockfd(s->req);
    s_stop = false;
    s_stop_reason = NULL;
    s_frames = s_skipped = s_audio_chunks = 0;
    s_bytes = 0;
    s_fps_now = s_mbps_now = 0;
    s_heap_low = SIZE_MAX;
    s_kind = kind;
    s_ev_head = s_ev_tail = 0;
    s_sess = s;
    if (xTaskCreatePinnedToCore(sess_task, "av", 6144, s, 5, NULL, 0) != pdPASS) {
        s_sess = NULL;
        if (p->video) {
            cam_unuse(CAM_USER_STREAM);
        }
        httpd_req_async_handler_complete(s->req);
        heap_caps_free(s->ring);
        free(s);
        s_busy = false;
        *why = (av_refusal_t){503, "no_task", "No memory for the stream task."};
        return false;
    }
    return true;
}

void av_status_json(jw_t *w)
{
    jw_obj(w, "stream");
    bool busy = s_busy;
    jw_bool(w, "active", busy);
    if (busy) {
        sess_t *s = s_sess;
        jw_str(w, "kind", s_kind == AV_KIND_AV ? "av" : "mjpeg");
        jw_str(w, "client", s_client);
        jw_bool(w, "video", s ? s->p.video : false);
        jw_bool(w, "audio", s ? s->p.audio : false);
        jw_int(w, "secs", (esp_timer_get_time() - s_t0) / 1000000);
        jw_num(w, "fps", s_fps_now, 2);
        jw_num(w, "mbps", s_mbps_now, 2);
        jw_int(w, "frames", s_frames);
        jw_int(w, "skipped", s_skipped);
    }
    jw_obj_end(w);
}
