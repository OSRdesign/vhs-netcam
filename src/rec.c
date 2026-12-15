#include "rec.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "args.h"
#include "av.h"
#include "cam.h"
#include "config.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "health.h"
#include "mbedtls/sha256.h"
#include "mic.h"
#include "out.h"
#include "sd.h"
#include "stats.h"
#include "store.h"
#include "sysinfo.h"

#define FILE_HDR_SIZE 64
#define RING_BYTES (2 * 1024 * 1024)   // PSRAM between the producers and the card writer
#define WRITE_BS (32 * 1024)            // card write size (F0b: the fastest with an internal buffer)
#define SYNC_S 5                        // fsync period
#define MIN_FREE_CARD (64ull * 1024 * 1024)
#define REPORT_US 10000000

typedef struct __attribute__((packed)) {
    char type[4];
    uint32_t len;
    uint64_t t_us;
    uint32_t seq;
    uint32_t aux;
} rec_hdr_t;

_Static_assert(sizeof(rec_hdr_t) == 24, "record header is 24 bytes");

static rec_opts_t s_o;
static int s_size;
static int s_quality;
static volatile bool s_running;
static volatile bool s_stop;
static const char *volatile s_reason;
static char s_name[16];
static char s_last_name[16];
static const char *s_last_reason = "";
static int s_fd = -1;
static int64_t s_t0;

// Ring in PSRAM between the producers (the recorder task, the microphone task)
// and the card writer. s_prod / s_cons count bytes since the start; both under s_lock.
static uint8_t *s_ring;
static size_t s_cap;
static uint64_t s_prod;
static uint64_t s_cons;
static uint64_t s_peak;
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_writer;
static SemaphoreHandle_t s_writer_done;
static volatile bool s_producers_done;
static uint8_t *s_stage;              // internal DMA buffer, when one was free
static mbedtls_sha256_context s_sha;

// Statistics
static volatile uint32_t s_frames, s_skipped, s_drop_v, s_drop_a, s_aud_chunks;
static volatile uint64_t s_aud_samples, s_vbytes;
static uint32_t s_aseq;
static volatile uint64_t s_w_bytes;
static volatile uint32_t s_w_max_us, s_w_win_max_us;
static volatile int s_w_errno;
static volatile size_t s_heap_low;

void rec_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_writer_done = xSemaphoreCreateBinary();
}

static void heap_sample(void)
{
    size_t h = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (h < s_heap_low) {
        s_heap_low = h;
    }
}

static void ring_copy_in(uint64_t pos, const void *src, size_t n)
{
    size_t off = (size_t)(pos % s_cap);
    size_t first = n < s_cap - off ? n : s_cap - off;
    memcpy(s_ring + off, src, first);
    if (n > first) {
        memcpy(s_ring, (const uint8_t *)src + first, n - first);
    }
}

static void ring_copy_out(uint64_t pos, void *dst, size_t n)
{
    size_t off = (size_t)(pos % s_cap);
    size_t first = n < s_cap - off ? n : s_cap - off;
    memcpy(dst, s_ring + off, first);
    if (n > first) {
        memcpy((uint8_t *)dst + first, s_ring, n - first);
    }
}

// Puts a whole record (or nothing) into the ring. False when it does not fit.
static bool ring_put(const void *a, size_t na, const void *b, size_t nb)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint64_t used = s_prod - s_cons;
    if (s_producers_done || used + na + nb > s_cap) {
        xSemaphoreGive(s_lock);
        return false;
    }
    ring_copy_in(s_prod, a, na);
    if (nb) {
        ring_copy_in(s_prod + na, b, nb);
    }
    s_prod += na + nb;
    used += na + nb;
    if (used > s_peak) {
        s_peak = used;
    }
    xSemaphoreGive(s_lock);
    TaskHandle_t w = s_writer;
    if (w) {
        xTaskNotifyGive(w);
    }
    return true;
}

static uint64_t ring_used(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint64_t used = s_prod - s_cons;
    xSemaphoreGive(s_lock);
    return used;
}

static void audio_sink(const mic_block_t *b, void *ctx)
{
    (void)ctx;
    rec_hdr_t h = {.type = {'P', 'C', 'M', ' '},
                   .len = (uint32_t)(b->n * sizeof(int16_t)),
                   .t_us = (uint64_t)b->t_us,
                   .seq = s_aseq++,
                   .aux = (uint32_t)b->n};
    if (ring_put(&h, sizeof(h), b->samples, b->n * sizeof(int16_t))) {
        s_aud_chunks++;
        s_aud_samples += b->n;
    } else {
        s_drop_a++;
    }
}

static bool write_all(const void *buf, size_t n, uint32_t *us_out)
{
    int64_t t0 = esp_timer_get_time();
    ssize_t w = write(s_fd, buf, n);
    *us_out = (uint32_t)(esp_timer_get_time() - t0);
    if (w != (ssize_t)n) {
        s_w_errno = w < 0 ? errno : ENOSPC;
        return false;
    }
    return true;
}

static void writer_task(void *arg)
{
    (void)arg;
    int64_t next_sync = esp_timer_get_time() + SYNC_S * 1000000LL;
    for (;;) {
        bool ending = s_producers_done;   // read before the fill level
        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint64_t avail = s_prod - s_cons;
        uint64_t cons = s_cons;
        xSemaphoreGive(s_lock);
        if (avail >= WRITE_BS || (ending && avail > 0)) {
            size_t n = avail >= WRITE_BS ? WRITE_BS : (size_t)avail;
            const uint8_t *src;
            if (s_stage) {
                ring_copy_out(cons, s_stage, n);
                src = s_stage;
            } else {
                size_t off = (size_t)(cons % s_cap);
                if (off + n > s_cap) {
                    n = s_cap - off;
                }
                src = s_ring + off;
            }
            mbedtls_sha256_update(&s_sha, src, n);
            uint32_t us;
            if (!write_all(src, n, &us)) {
                s_reason = "write_error";
                s_stop = true;
                break;
            }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_cons += n;
            xSemaphoreGive(s_lock);
            s_w_bytes += n;
            if (us > s_w_max_us) {
                s_w_max_us = us;
            }
            if (us > s_w_win_max_us) {
                s_w_win_max_us = us;
            }
            heap_sample();
            if (esp_timer_get_time() >= next_sync) {
                fsync(s_fd);
                next_sync = esp_timer_get_time() + SYNC_S * 1000000LL;
            }
            continue;
        }
        if (ending) {
            break;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
    }
    xSemaphoreGive(s_writer_done);
    vTaskDelete(NULL);
}

static void put_u16(uint8_t *p, uint16_t v)
{
    memcpy(p, &v, 2);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static void put_u64(uint8_t *p, uint64_t v)
{
    memcpy(p, &v, 8);
}

static void emit_progress(int64_t now, double secs, uint32_t frames, uint64_t vbytes, uint64_t wbytes)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "rec");
    rep_str(&r, "name", s_name);
    rep_fix(&r, "t", (now - s_t0) / 1e6, 0);
    rep_fix(&r, "fps", secs > 0 ? frames / secs : 0, 2);
    rep_fix(&r, "kb_avg", frames ? vbytes / 1024.0 / frames : 0, 1);
    rep_fix(&r, "wMBps", secs > 0 ? wbytes / secs / 1e6 : 0, 3);
    rep_int(&r, "ring_kb", (long long)(ring_used() / 1024));
    rep_int(&r, "ring_peak_kb", (long long)(s_peak / 1024));
    rep_int(&r, "drop_v", s_drop_v);
    rep_int(&r, "skipped", s_skipped);
    rep_int(&r, "drop_a", s_drop_a);
    rep_fix(&r, "wr_max_ms", s_w_win_max_us / 1000.0, 1);
    rep_int(&r, "heap_int", (long long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));
    rep_int(&r, "heap_int_low", (long long)(s_heap_low / 1024));
    rep_fix(&r, "temp", si_temp_c(), 1);
    rep_str(&r, "thermal", th_name(health_thermal()));
    rep_int(&r, "stream", av_busy() ? 1 : 0);
    out_emit(&r);
    s_w_win_max_us = 0;
}

static void rec_task(void *arg)
{
    (void)arg;
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    cam_subscribe(self);
    bool audio = s_o.audio && mic_ok();
    {
        uint8_t h[FILE_HDR_SIZE] = {0};
        memcpy(h, "VHSREC1", 8);
        put_u32(h + 8, FILE_HDR_SIZE);
        put_u32(h + 12, 1);
        put_u16(h + 16, F0_SIZES[s_size].w);
        put_u16(h + 18, F0_SIZES[s_size].h);
        h[20] = (uint8_t)s_quality;
        h[21] = (uint8_t)CAM_XCLK_MHZ;
        put_u32(h + 24, audio ? (uint32_t)mic_rate() : 0);
        put_u16(h + 28, 1);
        put_u16(h + 30, 16);
        put_u64(h + 32, (uint64_t)esp_timer_get_time());
        strncpy((char *)h + 40, esp_app_get_description()->version, 15);
        ring_put(h, sizeof(h), NULL, 0);
    }
    xTaskCreatePinnedToCore(writer_task, "recw", 4096, NULL, 4, &s_writer, 0);
    if (audio) {
        s_aseq = 0;
        audio = mic_add_sink(audio_sink, NULL);
    }
    {
        char buf[REP_LINE_MAX];
        rep_t r;
        rep_begin(&r, buf, sizeof(buf), "rec_start");
        rep_str(&r, "name", s_name);
        rep_str(&r, "size", F0_SIZES[s_size].name);
        rep_int(&r, "q", s_quality);
        rep_int(&r, "fps_cap", store()->fps_cap);
        rep_int(&r, "audio", audio ? 1 : 0);
        rep_int(&r, "secs", s_o.secs);
        rep_str(&r, "wsrc", s_stage ? "int" : "psram");
        rep_int(&r, "stream", av_busy() ? 1 : 0);
        si_rep_mem(&r);
        out_emit(&r);
    }

    float temp_first = si_temp_c();
    uint32_t last_seq = 0, vseq = 0;
    int64_t win_t0 = s_t0, ts_last = 0;
    uint32_t win_frames = 0, iv_max = 0;
    uint64_t win_vbytes = 0, win_w0 = 0;
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (s_stop) {
            break;
        }
        if (s_o.secs > 0 && now - s_t0 >= (int64_t)s_o.secs * 1000000) {
            s_reason = "done";
            break;
        }
        cam_frame_t *f = cam_latest(last_seq);
        if (f) {
            if (last_seq && f->seq > last_seq + 1) {
                s_skipped += f->seq - last_seq - 1;
            }
            last_seq = f->seq;
            if (ts_last && f->t_us > ts_last && (uint32_t)(f->t_us - ts_last) > iv_max) {
                iv_max = (uint32_t)(f->t_us - ts_last);
            }
            ts_last = f->t_us;
            rec_hdr_t h = {.type = {'J', 'P', 'E', 'G'},
                           .len = (uint32_t)f->len,
                           .t_us = (uint64_t)f->t_us,
                           .seq = vseq,
                           .aux = ((uint32_t)f->w << 16) | f->h};
            bool ok = ring_put(&h, sizeof(h), f->buf, f->len);
            size_t len = f->len;
            cam_put(f);
            heap_sample();
            if (ok) {
                vseq++;
                s_frames++;
                s_vbytes += len;
                win_frames++;
                win_vbytes += len;
            } else {
                s_drop_v++;
            }
        } else {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        }
        now = esp_timer_get_time();
        if (now - win_t0 >= REPORT_US) {
            uint64_t wb = s_w_bytes;
            emit_progress(now, (now - win_t0) / 1e6, win_frames, win_vbytes, wb - win_w0);
            win_t0 = now;
            win_frames = 0;
            win_vbytes = 0;
            win_w0 = wb;
        }
    }
    const char *reason = s_reason ? s_reason : "stop";
    double rec_secs = (esp_timer_get_time() - s_t0) / 1e6;
    if (audio) {
        mic_remove_sink(audio_sink, NULL);
    }
    cam_unsubscribe(self);
    cam_unuse(CAM_USER_REC);

    // Drain the ring, then the END record, fsync and close.
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_producers_done = true;
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_writer);
    xSemaphoreTake(s_writer_done, portMAX_DELAY);
    s_writer = NULL;
    {
        char text[300];
        int n = snprintf(text, sizeof(text),
                         "frames=%lu drop_v=%lu skipped=%lu aud_chunks=%lu aud_samples=%llu drop_a=%lu secs=%.2f "
                         "reason=%s",
                         (unsigned long)s_frames, (unsigned long)s_drop_v, (unsigned long)s_skipped,
                         (unsigned long)s_aud_chunks, (unsigned long long)s_aud_samples, (unsigned long)s_drop_a,
                         rec_secs, reason);
        rec_hdr_t h = {.type = {'E', 'N', 'D', ' '},
                       .len = (uint32_t)n,
                       .t_us = (uint64_t)esp_timer_get_time(),
                       .seq = 0,
                       .aux = 0};
        uint32_t us;
        if (!s_w_errno) {
            mbedtls_sha256_update(&s_sha, (const uint8_t *)&h, sizeof(h));
            mbedtls_sha256_update(&s_sha, (const uint8_t *)text, (size_t)n);
            if (write_all(&h, sizeof(h), &us) && write_all(text, (size_t)n, &us)) {
                s_w_bytes += sizeof(h) + (size_t)n;
            }
        }
    }
    fsync(s_fd);
    close(s_fd);
    s_fd = -1;
    uint8_t dig[32];
    mbedtls_sha256_finish(&s_sha, dig);
    mbedtls_sha256_free(&s_sha);
    char hex[65];
    for (int i = 0; i < 32; i++) {
        snprintf(hex + 2 * i, 3, "%02x", dig[i]);
    }
    {
        char buf[REP_LINE_MAX];
        rep_t r;
        rep_begin(&r, buf, sizeof(buf), "rec_end");
        rep_str(&r, "name", s_name);
        rep_fix(&r, "secs", rec_secs, 1);
        rep_int(&r, "frames", s_frames);
        rep_fix(&r, "fps", rec_secs > 0 ? s_frames / rec_secs : 0, 2);
        rep_fix(&r, "kb_avg", s_frames ? s_vbytes / 1024.0 / s_frames : 0, 1);
        rep_int(&r, "drop_v", s_drop_v);
        rep_int(&r, "skipped", s_skipped);
        rep_fix(&r, "iv_max_ms", iv_max / 1000.0, 1);
        rep_int(&r, "aud_samples", (long long)s_aud_samples);
        rep_int(&r, "drop_a", s_drop_a);
        rep_int(&r, "bytes", (long long)s_w_bytes);
        rep_fix(&r, "MBps", rec_secs > 0 ? s_w_bytes / rec_secs / 1e6 : 0, 3);
        rep_fix(&r, "wr_max_ms", s_w_max_us / 1000.0, 1);
        rep_int(&r, "ring_peak_kb", (long long)(s_peak / 1024));
        rep_int(&r, "heap_int_low", (long long)(s_heap_low / 1024));
        rep_fix(&r, "temp_first", temp_first, 1);
        rep_fix(&r, "temp_now", si_temp_c(), 1);
        rep_str(&r, "reason", reason);
        if (s_w_errno) {
            rep_str(&r, "werr", strerror(s_w_errno));
        }
        out_emit(&r);
        rep_begin(&r, buf, sizeof(buf), "rec_sum");
        rep_str(&r, "name", s_name);
        rep_int(&r, "bytes", (long long)s_w_bytes);
        rep_str(&r, "sha256", hex);
        out_emit(&r);
    }
    char ev[96];
    snprintf(ev, sizeof(ev), "{\"event\":\"recording\",\"state\":\"stopped\",\"reason\":\"%s\"}", reason);
    av_event(ev);
    heap_caps_free(s_ring);
    s_ring = NULL;
    if (s_stage) {
        heap_caps_free(s_stage);
        s_stage = NULL;
    }
    snprintf(s_last_name, sizeof(s_last_name), "%s", s_name);
    s_last_reason = reason;
    s_name[0] = '\0';
    sd_release();
    s_running = false;
    vTaskDelete(NULL);
}

static bool refuse(rec_refusal_t *why, int status, const char *code, const char *message)
{
    why->status = status;
    why->code = code;
    why->message = message;
    return false;
}

bool rec_start(const rec_opts_t *o, char *name, size_t cap, rec_refusal_t *why)
{
    if (s_running) {
        return refuse(why, 409, "recording", "A recording runs.");
    }
    if (!cam_present()) {
        return refuse(why, 503, "no_camera", "No camera was found at start.");
    }
    if (health_thermal() == TH_PAUSE) {
        return refuse(why, 503, "over_temp", "The camera is paused: the chip is too hot.");
    }
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < MIN_FREE_INTERNAL) {
        return refuse(why, 503, "low_memory", "Not enough free internal memory to record.");
    }
    cam_status_t cs;
    cam_status(&cs);
    int size = o->size;
    if (size < 0) {
        size = (cs.users & CAM_USER_STREAM) ? cs.size : store()->size;
    }
    if (av_busy() && size > f0_size_find(REC_STREAM_MAX_SIZE)) {
        return refuse(why, 409, "stream_too_large",
                      "A stream runs: recording beside it works up to " REC_STREAM_MAX_SIZE ".");
    }
    const char *err = NULL;
    if (!sd_acquire(&err)) {
        return refuse(why, 503, err ? err : "no_card", "The microSD card cannot be used.");
    }
    if (sd_free_bytes() < MIN_FREE_CARD) {
        sd_release();
        return refuse(why, 507, "card_full", "Less than 64 MB free on the card.");
    }
    if (!sd_ensure_dir() || !sd_next_rec_name(s_name, sizeof(s_name))) {
        sd_release();
        return refuse(why, 500, "card_folder", "The recordings folder cannot be used.");
    }
    cam_err_t ce = cam_use(CAM_USER_REC, size, o->quality);
    if (ce != CAM_OK) {
        sd_release();
        s_name[0] = '\0';
        if (ce == CAM_ERR_SIZE) {
            return refuse(why, 409, "camera_busy", "A stream uses the camera at another size or quality.");
        }
        if (ce == CAM_ERR_UNSUPPORTED) {
            return refuse(why, 400, "size_unsupported", "The sensor cannot make this size.");
        }
        return refuse(why, 503, "no_camera", "No camera was found at start.");
    }
    cam_status(&cs);
    s_size = cs.size;
    s_quality = cs.quality;
    s_o = *o;
    s_cap = (RING_BYTES / WRITE_BS) * WRITE_BS;
    s_ring = heap_caps_malloc(s_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_stage = heap_caps_aligned_alloc(4, WRITE_BS, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    char path[300];
    sd_path(s_name, path, sizeof(path));
    s_fd = s_ring ? open(path, O_WRONLY | O_CREAT | O_EXCL, 0644) : -1;
    if (s_fd < 0) {
        heap_caps_free(s_ring);
        s_ring = NULL;
        heap_caps_free(s_stage);
        s_stage = NULL;
        s_name[0] = '\0';
        cam_unuse(CAM_USER_REC);
        sd_release();
        return refuse(why, 500, "open_failed", "The file could not be made.");
    }
    s_prod = s_cons = s_peak = 0;
    s_producers_done = false;
    s_stop = false;
    s_reason = NULL;
    s_frames = s_skipped = s_drop_v = s_drop_a = s_aud_chunks = 0;
    s_aud_samples = s_vbytes = 0;
    s_w_bytes = 0;
    s_w_max_us = s_w_win_max_us = 0;
    s_w_errno = 0;
    s_heap_low = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_writer = NULL;
    mbedtls_sha256_init(&s_sha);
    mbedtls_sha256_starts(&s_sha, 0);
    s_t0 = esp_timer_get_time();
    s_running = true;
    if (xTaskCreatePinnedToCore(rec_task, "rec", 5120, NULL, 5, NULL, 1) != pdPASS) {
        close(s_fd);
        s_fd = -1;
        unlink(path);
        heap_caps_free(s_ring);
        s_ring = NULL;
        heap_caps_free(s_stage);
        s_stage = NULL;
        mbedtls_sha256_free(&s_sha);
        s_name[0] = '\0';
        cam_unuse(CAM_USER_REC);
        sd_release();
        s_running = false;
        return refuse(why, 503, "no_task", "No memory for the recorder task.");
    }
    snprintf(name, cap, "%s", s_name);
    char ev[96];
    snprintf(ev, sizeof(ev), "{\"event\":\"recording\",\"state\":\"started\",\"name\":\"%s\"}", s_name);
    av_event(ev);
    return true;
}

void rec_stop_reason(const char *reason)
{
    if (s_running && !s_stop) {
        s_reason = reason;
        s_stop = true;
    }
}

void rec_stop(void)
{
    rec_stop_reason("stop");
}

bool rec_running(void)
{
    return s_running;
}

bool rec_is_file(const char *name)
{
    return s_running && name && s_name[0] && strcmp(name, s_name) == 0;
}

void rec_status_json(jw_t *w)
{
    jw_obj(w, "recording");
    bool on = s_running;
    jw_bool(w, "active", on);
    if (on) {
        double secs = (esp_timer_get_time() - s_t0) / 1e6;
        jw_str(w, "name", s_name);
        jw_str(w, "size", F0_SIZES[s_size].name);
        jw_int(w, "quality", s_quality);
        jw_bool(w, "audio", s_o.audio);
        jw_num(w, "secs", secs, 1);
        jw_int(w, "limit_secs", s_o.secs);
        jw_int(w, "frames", s_frames);
        jw_num(w, "fps", secs > 0 ? s_frames / secs : 0, 2);
        jw_int(w, "dropped", s_drop_v);
        jw_int(w, "audio_dropped", s_drop_a);
        jw_int(w, "bytes", (long long)s_w_bytes);
        jw_int(w, "ring_kb", (long long)(ring_used() / 1024));
    } else if (s_last_name[0]) {
        jw_str(w, "last", s_last_name);
        jw_str(w, "last_reason", s_last_reason);
    }
    jw_obj_end(w);
}
