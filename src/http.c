#include "http.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "args.h"
#include "cam.h"
#include "config.h"
#include "esp_http_server.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mic.h"
#include "net.h"
#include "netperf.h"
#include "netrules.h"
#include "out.h"
#include "rec.h"
#include "sd.h"
#include "stats.h"
#include "sysinfo.h"

#define BOUNDARY "vhsnetcamf0frame"

static httpd_handle_t s_server;
static char s_token[33];
static volatile bool s_stop_stream;
static volatile bool s_stop_blast;
static volatile bool s_blast_busy;
static volatile bool s_get_busy;
static volatile bool s_stop_get;
static int64_t s_last_auth_fail;

// ---- access ----------------------------------------------------------------

static bool peer_is_private(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    if (getpeername(fd, (struct sockaddr *)&ss, &len) != 0) {
        return false;
    }
    if (ss.ss_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)&ss;
        return ipv4_is_private(ntohl(in->sin_addr.s_addr));
    }
#if CONFIG_LWIP_IPV6
    if (ss.ss_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)&ss;
        const uint32_t *w = in6->sin6_addr.un.u32_addr;
        if (w[0] == 0 && w[1] == 0 && w[2] == htonl(0xffff)) {  // IPv4 mapped
            return ipv4_is_private(ntohl(w[3]));
        }
        const uint8_t *b = in6->sin6_addr.un.u8_addr;
        return (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) || (b[0] & 0xfe) == 0xfc;  // link-local, ULA
    }
#endif
    return false;
}

static void get_query(httpd_req_t *req, char *query, size_t cap)
{
    query[0] = '\0';
    if (httpd_req_get_url_query_len(req) + 1 > cap ||
        httpd_req_get_url_query_str(req, query, cap) != ESP_OK) {
        query[0] = '\0';
    }
}

static void send_text(httpd_req_t *req, const char *status, const char *text)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, text);
}

// True when the request may go on; otherwise the answer has been sent.
static bool allowed(httpd_req_t *req, const char *query)
{
    if (!peer_is_private(req)) {
        send_text(req, "403 Forbidden", "LAN clients only\n");
        return false;
    }
    char given[48] = "";
    if (httpd_query_key_value(query, "t", given, sizeof(given)) != ESP_OK) {
        char hdr[64] = "";
        if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
            strncmp(hdr, "Bearer ", 7) == 0) {
            snprintf(given, sizeof(given), "%s", hdr + 7);
        }
    }
    if (token_equal(given, s_token)) {
        return true;
    }
    int64_t now = esp_timer_get_time();
    if (now - s_last_auth_fail < 1000000) {
        send_text(req, "429 Too Many Requests", "wait a second\n");
    } else {
        send_text(req, "401 Unauthorized", "token needed: see the serial console's info\n");
    }
    s_last_auth_fail = now;
    return false;
}

// Reads size / q / xclk / fps / secs; false (and a 400 sent) on a bad value.
typedef struct {
    int size;
    int q;
    int xclk;
    int fps;
    int secs;
} pic_args_t;

static bool parse_pic(httpd_req_t *req, const char *query, pic_args_t *p, int def_size)
{
    char v[16];
    long n;
    p->size = def_size;
    p->q = DEF_QUALITY;
    p->xclk = DEF_XCLK_MHZ;
    p->fps = 0;
    p->secs = 0;
    if (httpd_query_key_value(query, "size", v, sizeof(v)) == ESP_OK) {
        p->size = f0_size_find(v);
        if (p->size < 0) {
            send_text(req, "400 Bad Request", "size: QVGA VGA SVGA XGA HD SXGA UXGA FHD QXGA\n");
            return false;
        }
    }
    struct {
        const char *key;
        long min, max;
        int *dst;
    } ints[] = {
        {"q", 0, 63, &p->q},
        {"xclk", 5, 40, &p->xclk},
        {"fps", 0, 60, &p->fps},
        {"secs", 0, 86400, &p->secs},
    };
    for (size_t i = 0; i < sizeof(ints) / sizeof(ints[0]); i++) {
        if (httpd_query_key_value(query, ints[i].key, v, sizeof(v)) == ESP_OK) {
            if (!args_int(v, ints[i].min, ints[i].max, &n)) {
                send_text(req, "400 Bad Request", "bad number\n");
                return false;
            }
            *ints[i].dst = (int)n;
        }
    }
    return true;
}

// ---- / ---------------------------------------------------------------------

static esp_err_t root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req,
                       "vhs-netcam F0 probe\n"
                       "/stream?t=TOKEN[&size=SVGA][&q=12][&xclk=20][&fps=0][&secs=0]\n"
                       "/snapshot.jpg?t=TOKEN[&size=SVGA][&q=12][&xclk=20]\n"
                       "/blast?t=TOKEN[&secs=10]\n"
                       "/sd/list?t=TOKEN   the probe folder on the microSD card (JSON)\n"
                       "/sd/get?t=TOKEN&f=rec-0001.vrec   one probe file (Range requests work)\n"
                       "POST /sd/del?t=TOKEN&f=rec-0001.vrec   delete one probe file (f=all: every one)\n"
                       "The token is in the serial console's info.\n");
    return ESP_OK;
}

// ---- /snapshot.jpg -----------------------------------------------------------

static esp_err_t snapshot_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    pic_args_t p;
    if (!allowed(req, query) || !parse_pic(req, query, &p, 2 /* SVGA */)) {
        return ESP_OK;
    }
    if (!cam_claim("snapshot")) {
        send_text(req, "409 Conflict", "the camera is in use\n");
        return ESP_OK;
    }
    int64_t t0 = esp_timer_get_time();
    camera_fb_t *fb = NULL;
    if (cam_open(p.xclk, DEF_FB_COUNT) == ESP_OK && p.size <= cam_max_size() &&
        cam_set(p.size, p.q) == ESP_OK) {
        cam_warm_up(500, 3);
        fb = esp_camera_fb_get();
    }
    int64_t t1 = esp_timer_get_time();
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "snapshot");
    rep_str(&r, "size", F0_SIZES[p.size].name);
    rep_int(&r, "q", p.q);
    if (fb) {
        char ts[32];
        snprintf(ts, sizeof(ts), "%lld.%06ld", (long long)fb->timestamp.tv_sec, (long)fb->timestamp.tv_usec);
        httpd_resp_set_type(req, "image/jpeg");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_set_hdr(req, "X-Timestamp", ts);
        esp_err_t e = httpd_resp_send(req, (const char *)fb->buf, (ssize_t)fb->len);
        rep_int(&r, "w", fb->width);
        rep_int(&r, "h", fb->height);
        rep_fix(&r, "kb", fb->len / 1024.0, 1);
        rep_int(&r, "whole", jpeg_looks_whole(fb->buf, fb->len) ? 1 : 0);
        rep_int(&r, "grab_ms", (t1 - t0) / 1000);
        rep_int(&r, "send_ms", (esp_timer_get_time() - t1) / 1000);
        rep_str(&r, "sent", e == ESP_OK ? "1" : "0");
        esp_camera_fb_return(fb);
    } else {
        send_text(req, "503 Service Unavailable", "no frame from the camera\n");
        rep_str(&r, "err", "no_frame");
    }
    out_emit(&r);
    cam_close();
    cam_release();
    return ESP_OK;
}

// ---- /stream ---------------------------------------------------------------

typedef struct {
    httpd_req_t *req;
    pic_args_t p;
} job_t;

static void emit_stream(const char *kind, int64_t t0, uint32_t frames, uint64_t bytes, double secs, const acc_t *len,
                        const acc_t *grab, const acc_t *send, const char *reason)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), kind);
    rep_fix(&r, "t", (esp_timer_get_time() - t0) / 1e6, 0);
    rep_fix(&r, "fps", secs > 0 ? frames / secs : 0, 2);
    rep_fix(&r, "mbps", secs > 0 ? bytes * 8.0 / secs / 1e6 : 0, 2);
    rep_fix(&r, "kb_avg", acc_avg(len) / 1024.0, 1);
    rep_fix(&r, "grab_ms", acc_avg(grab) / 1000.0, 1);
    rep_fix(&r, "send_ms", acc_avg(send) / 1000.0, 1);
    rep_fix(&r, "send_max", send->n ? send->max / 1000.0 : 0, 1);
    rep_int(&r, "rssi", net_rssi());
    rep_fix(&r, "temp", si_temp_c(), 1);
    rep_int(&r, "heap_int", (long long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    if (mic_running()) {
        rep_fix(&r, "mic_dbfs", mic_last_rms_dbfs(), 1);
    }
    if (reason) {
        rep_str(&r, "reason", reason);
    }
    out_emit(&r);
}

static void stream_task(void *arg)
{
    job_t *job = arg;
    httpd_req_t *req = job->req;
    const pic_args_t *p = &job->p;
    const char *reason = "done";

    if (cam_open(p->xclk, DEF_FB_COUNT) != ESP_OK || p->size > cam_max_size() || cam_set(p->size, p->q) != ESP_OK) {
        send_text(req, "503 Service Unavailable", "the camera did not start\n");
        char buf[REP_LINE_MAX];
        rep_t r;
        rep_begin(&r, buf, sizeof(buf), "err");
        rep_str(&r, "in", "stream");
        rep_str(&r, "err", p->size > cam_max_size() ? "size_above_sensor_max" : "cam_error");
        out_emit(&r);
        goto done;
    }
    cam_warm_up(500, 2);

    char start[96];
    snprintf(start, sizeof(start), "multipart/x-mixed-replace;boundary=%s", BOUNDARY);
    httpd_resp_set_type(req, start);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    {
        char buf[REP_LINE_MAX];
        rep_t r;
        rep_begin(&r, buf, sizeof(buf), "stream_start");
        rep_str(&r, "size", F0_SIZES[p->size].name);
        rep_int(&r, "q", p->q);
        rep_int(&r, "xclk", p->xclk);
        rep_int(&r, "fps_cap", p->fps);
        rep_str(&r, "ps", net_power_save());
        out_emit(&r);
    }

    int64_t t0 = esp_timer_get_time();
    int64_t win_t0 = t0;
    int64_t next_due = t0;
    uint32_t frames = 0, win_frames = 0, misses = 0;
    uint64_t bytes = 0, win_bytes = 0;
    acc_t len, grab, send, wlen, wgrab, wsend;
    acc_reset(&len);
    acc_reset(&grab);
    acc_reset(&send);
    acc_reset(&wlen);
    acc_reset(&wgrab);
    acc_reset(&wsend);

    for (;;) {
        if (s_stop_stream) {
            reason = "stop";
            break;
        }
        if (p->secs > 0 && esp_timer_get_time() - t0 >= (int64_t)p->secs * 1000000) {
            reason = "done";
            break;
        }
        int64_t g0 = esp_timer_get_time();
        camera_fb_t *fb = esp_camera_fb_get();
        int64_t g1 = esp_timer_get_time();
        if (!fb) {
            if (++misses >= 5) {
                reason = "cam_error";
                break;
            }
            continue;
        }
        misses = 0;
        char part[160];
        int n = snprintf(part, sizeof(part),
                         "--" BOUNDARY "\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n"
                         "X-Timestamp: %lld.%06ld\r\n\r\n",
                         (unsigned)fb->len, (long long)fb->timestamp.tv_sec, (long)fb->timestamp.tv_usec);
        esp_err_t e = httpd_resp_send_chunk(req, part, n);
        if (e == ESP_OK) {
            e = httpd_resp_send_chunk(req, (const char *)fb->buf, (ssize_t)fb->len);
        }
        if (e == ESP_OK) {
            e = httpd_resp_send_chunk(req, "\r\n", 2);
        }
        int64_t s1 = esp_timer_get_time();
        size_t flen = fb->len;
        esp_camera_fb_return(fb);
        if (e != ESP_OK) {
            reason = "client_closed";
            break;
        }
        frames++;
        win_frames++;
        bytes += flen;
        win_bytes += flen;
        acc_add(&len, (uint32_t)flen);
        acc_add(&wlen, (uint32_t)flen);
        acc_add(&grab, (uint32_t)(g1 - g0));
        acc_add(&wgrab, (uint32_t)(g1 - g0));
        acc_add(&send, (uint32_t)(s1 - g1));
        acc_add(&wsend, (uint32_t)(s1 - g1));

        int64_t now = esp_timer_get_time();
        if (now - win_t0 >= (int64_t)DEF_REPORT_S * 1000000) {
            emit_stream("stream", t0, win_frames, win_bytes, (now - win_t0) / 1e6, &wlen, &wgrab, &wsend, NULL);
            win_t0 = now;
            win_frames = 0;
            win_bytes = 0;
            acc_reset(&wlen);
            acc_reset(&wgrab);
            acc_reset(&wsend);
        }
        if (p->fps > 0) {
            next_due += 1000000 / p->fps;
            if (next_due > now) {
                vTaskDelay(pdMS_TO_TICKS((next_due - now) / 1000));
            } else {
                next_due = now;  // behind: do not try to catch up
            }
        }
    }
    if (strcmp(reason, "client_closed") != 0) {
        httpd_resp_send_chunk(req, NULL, 0);
    }
    emit_stream("stream_end", t0, frames, bytes, (esp_timer_get_time() - t0) / 1e6, &len, &grab, &send, reason);

done:
    cam_close();
    cam_release();
    httpd_req_async_handler_complete(req);
    free(job);
    vTaskDelete(NULL);
}

static esp_err_t stream_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        send_text(req, "500 Internal Server Error", "no memory\n");
        return ESP_OK;
    }
    if (!allowed(req, query) || !parse_pic(req, query, &job->p, 2 /* SVGA */)) {
        free(job);
        return ESP_OK;
    }
    if (!cam_claim("stream")) {
        free(job);
        send_text(req, "409 Conflict", "the camera is in use\n");
        return ESP_OK;
    }
    if (httpd_req_async_handler_begin(req, &job->req) != ESP_OK) {
        cam_release();
        free(job);
        send_text(req, "500 Internal Server Error", "busy\n");
        return ESP_OK;
    }
    s_stop_stream = false;
    if (xTaskCreatePinnedToCore(stream_task, "stream", 6144, job, 5, NULL, 1) != pdPASS) {
        cam_release();
        httpd_req_async_handler_complete(job->req);
        free(job);
    }
    return ESP_OK;
}

// ---- /blast ----------------------------------------------------------------

static bool chunk_send(void *ctx, const void *buf, size_t len)
{
    return httpd_resp_send_chunk((httpd_req_t *)ctx, buf, (ssize_t)len) == ESP_OK;
}

static void blast_task(void *arg)
{
    job_t *job = arg;
    httpd_resp_set_type(job->req, "application/octet-stream");
    netperf_run("blast", chunk_send, job->req, job->p.secs, &s_stop_blast);
    httpd_resp_send_chunk(job->req, NULL, 0);
    httpd_req_async_handler_complete(job->req);
    free(job);
    s_blast_busy = false;
    vTaskDelete(NULL);
}

static esp_err_t blast_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    long secs = 10;
    char v[16];
    if (httpd_query_key_value(query, "secs", v, sizeof(v)) == ESP_OK && !args_int(v, 1, 120, &secs)) {
        send_text(req, "400 Bad Request", "secs: 1-120\n");
        return ESP_OK;
    }
    if (s_blast_busy) {
        send_text(req, "409 Conflict", "a blast already runs\n");
        return ESP_OK;
    }
    job_t *job = calloc(1, sizeof(*job));
    if (!job || httpd_req_async_handler_begin(req, &job->req) != ESP_OK) {
        free(job);
        send_text(req, "500 Internal Server Error", "busy\n");
        return ESP_OK;
    }
    job->p.secs = (int)secs;
    s_blast_busy = true;
    s_stop_blast = false;
    if (xTaskCreatePinnedToCore(blast_task, "blast", 5120, job, 5, NULL, 1) != pdPASS) {
        httpd_req_async_handler_complete(job->req);
        free(job);
        s_blast_busy = false;
    }
    return ESP_OK;
}


// ---- /sd/list, /sd/get, /sd/del -------------------------------------------------

static esp_err_t sdlist_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    char *json = sd_list_json();
    if (!json) {
        send_text(req, "503 Service Unavailable", "the card is not mounted\n");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, json);
    free(json);
    return ESP_OK;
}

typedef struct {
    httpd_req_t *req;
    char name[16];
    uint64_t start;
    uint64_t end;      // inclusive
    uint64_t total;
    bool partial;
} get_job_t;

// httpd_send may send part of the buffer; a timeout is retried a few times.
static bool send_all(httpd_req_t *req, const char *buf, size_t n)
{
    int timeouts = 0;
    while (n > 0) {
        int s = httpd_send(req, buf, n);
        if (s == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 4) {
            continue;
        }
        if (s <= 0) {
            return false;
        }
        buf += s;
        n -= (size_t)s;
    }
    return true;
}

static void get_task(void *arg)
{
    get_job_t *job = arg;
    httpd_req_t *req = job->req;
    const char *reason = "done";
    char path[300];
    sd_probe_path(job->name, path, sizeof(path));
    bool internal = false;
    const size_t bs = 16384;
    char *data = sd_alloc_io(bs, &internal);
    int fd = data ? open(path, O_RDONLY) : -1;
    uint64_t sent = 0;
    int64_t rd_us = 0, tx_us = 0;
    size_t heap_low = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    int64_t t0 = esp_timer_get_time();
    if (fd < 0 || lseek(fd, (off_t)job->start, SEEK_SET) != (off_t)job->start) {
        reason = data ? "open_failed" : "no_memory";
        const char *msg = "HTTP/1.1 500 Internal Server Error\r\nContent-Type: text/plain\r\nContent-Length: 12\r\n\r\n"
                          "read failed\n";
        send_all(req, msg, strlen(msg));
    } else {
        char head[400];
        uint64_t len = job->end - job->start + 1;
        int n;
        if (job->partial) {
            n = snprintf(head, sizeof(head),
                         "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
                         "Content-Length: %llu\r\nContent-Range: bytes %llu-%llu/%llu\r\nAccept-Ranges: bytes\r\n"
                         "Cache-Control: no-store\r\nContent-Disposition: attachment; filename=\"%s\"\r\n\r\n",
                         (unsigned long long)len, (unsigned long long)job->start, (unsigned long long)job->end,
                         (unsigned long long)job->total, job->name);
        } else {
            n = snprintf(head, sizeof(head),
                         "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %llu\r\n"
                         "Accept-Ranges: bytes\r\nCache-Control: no-store\r\n"
                         "Content-Disposition: attachment; filename=\"%s\"\r\n\r\n",
                         (unsigned long long)len, job->name);
        }
        if (!send_all(req, head, (size_t)n)) {
            reason = "client_closed";
        } else {
            while (sent < len) {
                if (s_stop_get) {
                    reason = "stop";
                    break;
                }
                size_t want = len - sent < bs ? (size_t)(len - sent) : bs;
                int64_t a = esp_timer_get_time();
                ssize_t got = read(fd, data, want);
                int64_t b = esp_timer_get_time();
                rd_us += b - a;
                if (got <= 0) {
                    reason = "read_error";
                    break;
                }
                if (!send_all(req, data, (size_t)got)) {
                    reason = "client_closed";
                    break;
                }
                tx_us += esp_timer_get_time() - b;
                sent += (uint64_t)got;
                size_t h = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                if (h < heap_low) {
                    heap_low = h;
                }
            }
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    if (data) {
        heap_caps_free(data);
    }
    double secs = (esp_timer_get_time() - t0) / 1e6;
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sdget");
    rep_str(&r, "name", job->name);
    rep_int(&r, "start", (long long)job->start);
    rep_int(&r, "bytes", (long long)sent);
    rep_int(&r, "of", (long long)job->total);
    rep_fix(&r, "secs", secs, 2);
    rep_fix(&r, "MBps", secs > 0 ? sent / secs / 1e6 : 0, 3);
    rep_fix(&r, "rd_s", rd_us / 1e6, 2);
    rep_fix(&r, "tx_s", tx_us / 1e6, 2);
    rep_str(&r, "buf", internal ? "int" : "psram");
    rep_int(&r, "heap_int_low", (long long)(heap_low / 1024));
    rep_int(&r, "rssi", net_rssi());
    rep_fix(&r, "temp", si_temp_c(), 1);
    rep_str(&r, "cam", cam_owner());
    rep_str(&r, "reason", reason);
    out_emit(&r);
    httpd_req_async_handler_complete(req);
    free(job);
    s_get_busy = false;
    vTaskDelete(NULL);
}

// "bytes=a-b", "bytes=a-" or "bytes=-n". False when not satisfiable.
static bool parse_range(const char *h, uint64_t total, uint64_t *start, uint64_t *end)
{
    if (strncmp(h, "bytes=", 6) != 0 || total == 0) {
        return false;
    }
    const char *p = h + 6;
    char *q;
    if (*p == '-') {
        unsigned long long n = strtoull(p + 1, &q, 10);
        if (q == p + 1 || n == 0) {
            return false;
        }
        *start = n >= total ? 0 : total - n;
        *end = total - 1;
        return true;
    }
    unsigned long long a = strtoull(p, &q, 10);
    if (q == p || *q != '-' || a >= total) {
        return false;
    }
    p = q + 1;
    unsigned long long b = total - 1;
    if (*p) {
        b = strtoull(p, &q, 10);
        if (q == p || b < a) {
            return false;
        }
        if (b >= total) {
            b = total - 1;
        }
    }
    *start = a;
    *end = b;
    return true;
}

static esp_err_t sdget_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    char name[32] = "";
    char path[300];
    if (httpd_query_key_value(query, "f", name, sizeof(name)) != ESP_OK || !sd_probe_path(name, path, sizeof(path))) {
        send_text(req, "400 Bad Request", "f: a probe file name (see /sd/list)\n");
        return ESP_OK;
    }
    if (!sd_mounted()) {
        send_text(req, "503 Service Unavailable", "the card is not mounted\n");
        return ESP_OK;
    }
    if (rec_is_file(name)) {
        send_text(req, "409 Conflict", "this file is being recorded\n");
        return ESP_OK;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        send_text(req, "404 Not Found", "no such file\n");
        return ESP_OK;
    }
    if (s_get_busy) {
        send_text(req, "409 Conflict", "a download already runs\n");
        return ESP_OK;
    }
    get_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        send_text(req, "500 Internal Server Error", "no memory\n");
        return ESP_OK;
    }
    snprintf(job->name, sizeof(job->name), "%s", name);
    job->total = (uint64_t)st.st_size;
    job->start = 0;
    job->end = job->total ? job->total - 1 : 0;
    char range[64];
    if (httpd_req_get_hdr_value_str(req, "Range", range, sizeof(range)) == ESP_OK) {
        if (!parse_range(range, job->total, &job->start, &job->end)) {
            char cr[48];
            snprintf(cr, sizeof(cr), "bytes */%llu", (unsigned long long)job->total);
            httpd_resp_set_hdr(req, "Content-Range", cr);
            send_text(req, "416 Range Not Satisfiable", "bad range\n");
            free(job);
            return ESP_OK;
        }
        job->partial = true;
    }
    if (job->total == 0) {
        free(job);
        httpd_resp_set_type(req, "application/octet-stream");
        httpd_resp_send(req, "", 0);
        return ESP_OK;
    }
    if (httpd_req_async_handler_begin(req, &job->req) != ESP_OK) {
        free(job);
        send_text(req, "500 Internal Server Error", "busy\n");
        return ESP_OK;
    }
    s_get_busy = true;
    s_stop_get = false;
    if (xTaskCreatePinnedToCore(get_task, "sdget", 6144, job, 5, NULL, 0) != pdPASS) {
        httpd_req_async_handler_complete(job->req);
        free(job);
        s_get_busy = false;
    }
    return ESP_OK;
}

static esp_err_t sddel_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    char name[32] = "";
    if (httpd_query_key_value(query, "f", name, sizeof(name)) != ESP_OK ||
        (strcmp(name, "all") != 0 && !sd_name_ok(name))) {
        send_text(req, "400 Bad Request", "f: a probe file name or all\n");
        return ESP_OK;
    }
    if (!sd_mounted()) {
        send_text(req, "503 Service Unavailable", "the card is not mounted\n");
        return ESP_OK;
    }
    if (rec_is_file(name)) {
        send_text(req, "409 Conflict", "this file is being recorded\n");
        return ESP_OK;
    }
    int n = sd_rm(name);
    char msg[48];
    snprintf(msg, sizeof(msg), "deleted %d\n", n);
    send_text(req, n > 0 ? "200 OK" : "404 Not Found", msg);
    return ESP_OK;
}

// ---- server ----------------------------------------------------------------

void http_print_urls(void)
{
    if (!s_server || !net_connected()) {
        out_msg("HTTP: waiting for Wi-Fi.");
        return;
    }
    const char *ip = net_ip();
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "http");
    rep_str(&r, "ip", ip);
    rep_str(&r, "token", s_token);
    out_emit(&r);
    out_msg("  Stream:   http://%s/stream?t=%s&size=SVGA&q=12", ip, s_token);
    out_msg("  Snapshot: http://%s/snapshot.jpg?t=%s&size=UXGA", ip, s_token);
    out_msg("  Blast:    http://%s/blast?t=%s&secs=10", ip, s_token);
}

void http_on_connected(void)
{
    if (!s_token[0]) {
        // Wi-Fi is up, so the hardware RNG is a true random source here.
        uint8_t raw[16];
        esp_fill_random(raw, sizeof(raw));
        hex_encode(raw, sizeof(raw), s_token);
    }
    if (!s_server) {
        httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
        cfg.server_port = 80;
        cfg.max_open_sockets = 5;
        cfg.lru_purge_enable = true;
        cfg.core_id = 0;
        cfg.stack_size = 6144;
        cfg.max_uri_handlers = 10;
        if (httpd_start(&s_server, &cfg) != ESP_OK) {
            s_server = NULL;
            out_msg("HTTP server did not start.");
            return;
        }
        const httpd_uri_t uris[] = {
            {.uri = "/", .method = HTTP_GET, .handler = root_handler},
            {.uri = "/stream", .method = HTTP_GET, .handler = stream_handler},
            {.uri = "/snapshot.jpg", .method = HTTP_GET, .handler = snapshot_handler},
            {.uri = "/blast", .method = HTTP_GET, .handler = blast_handler},
            {.uri = "/sd/list", .method = HTTP_GET, .handler = sdlist_handler},
            {.uri = "/sd/get", .method = HTTP_GET, .handler = sdget_handler},
            {.uri = "/sd/del", .method = HTTP_POST, .handler = sddel_handler},
        };
        for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
            httpd_register_uri_handler(s_server, &uris[i]);
        }
    }
    http_print_urls();
}

void http_on_disconnected(void)
{
    // The server stays; a stream or blast ends by itself when its socket fails.
}

void http_stop_all(void)
{
    s_stop_stream = true;
    s_stop_blast = true;
    s_stop_get = true;
}
