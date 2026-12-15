#include "rec.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "args.h"
#include "cam.h"
#include "config.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "mic.h"
#include "net.h"
#include "out.h"
#include "sd.h"
#include "stats.h"
#include "sysinfo.h"

#define FILE_HDR_SIZE 64

typedef struct __attribute__((packed)) {
    char type[4];
    uint32_t len;
    uint64_t t_us;
    uint32_t seq;
    uint32_t aux;
} rec_hdr_t;

_Static_assert(sizeof(rec_hdr_t) == 24, "record header is 24 bytes");

static rec_args_t s_a;
static volatile bool s_running;
static volatile bool s_stop;
static char s_name[16];
static int s_fd = -1;

// Ring in PSRAM between the producers (camera loop, microphone task) and the
// card writer. s_prod / s_cons count bytes since the start; both under s_lock.
static uint8_t *s_ring;
static size_t s_cap;
static uint64_t s_prod;
static uint64_t s_cons;
static uint64_t s_peak;
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_writer;
static SemaphoreHandle_t s_writer_done;
static volatile bool s_producers_done;
static uint8_t *s_stage;              // internal DMA buffer (wsrc_int)
static mbedtls_sha256_context s_sha;

// Statistics
static volatile uint32_t s_drop_v;
static volatile uint32_t s_drop_a;
static volatile uint32_t s_aud_chunks;
static volatile uint64_t s_aud_samples;
static uint32_t s_aseq;
static volatile uint64_t s_w_bytes;
static volatile uint32_t s_w_calls;
static volatile uint64_t s_w_sum_us;
static volatile uint32_t s_w_max_us;
static volatile uint32_t s_w_win_max_us;
static volatile uint32_t s_w_over100;
static volatile uint32_t s_w_over250;
static volatile uint32_t s_sync_n;
static volatile uint32_t s_sync_max_us;
static volatile int s_w_errno;
static volatile size_t s_heap_low;

static void heap_sample(void)
{
    size_t h = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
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
    if (used + na + nb > s_cap) {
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

static void audio_sink(const int16_t *samples, size_t count, int64_t t_us)
{
    rec_hdr_t h = {.type = {'P', 'C', 'M', ' '},
                   .len = (uint32_t)(count * sizeof(int16_t)),
                   .t_us = (uint64_t)t_us,
                   .seq = s_aseq++,
                   .aux = (uint32_t)count};
    if (ring_put(&h, sizeof(h), samples, count * sizeof(int16_t))) {
        s_aud_chunks++;
        s_aud_samples += count;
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
    const size_t bs = (size_t)s_a.bs;
    int64_t next_sync = esp_timer_get_time() + (int64_t)s_a.sync_s * 1000000;
    for (;;) {
        bool ending = s_producers_done;   // read before the fill level
        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint64_t avail = s_prod - s_cons;
        uint64_t cons = s_cons;
        xSemaphoreGive(s_lock);
        if (avail >= bs || (ending && avail > 0)) {
            size_t n = avail >= bs ? bs : (size_t)avail;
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
                s_stop = true;
                break;
            }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_cons += n;
            xSemaphoreGive(s_lock);
            s_w_bytes += n;
            s_w_calls++;
            s_w_sum_us += us;
            if (us > s_w_max_us) {
                s_w_max_us = us;
            }
            if (us > s_w_win_max_us) {
                s_w_win_max_us = us;
            }
            s_w_over100 += us > 100000;
            s_w_over250 += us > 250000;
            heap_sample();
            if (s_a.sync_s > 0 && esp_timer_get_time() >= next_sync) {
                int64_t f0 = esp_timer_get_time();
                fsync(s_fd);
                uint32_t fus = (uint32_t)(esp_timer_get_time() - f0);
                s_sync_n++;
                if (fus > s_sync_max_us) {
                    s_sync_max_us = fus;
                }
                if (fus > s_w_win_max_us) {
                    s_w_win_max_us = fus;
                }
                next_sync = esp_timer_get_time() + (int64_t)s_a.sync_s * 1000000;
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

static void emit_err(const char *err)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "err");
    rep_str(&r, "in", "rec");
    rep_str(&r, "err", err);
    out_emit(&r);
}

static void rec_task(void *arg)
{
    (void)arg;
    const rec_args_t *a = &s_a;
    const char *reason = "done";
    bool mic_on = false;
    bool writer_on = false;
    bool main_done = false;

    if (cam_open(a->xclk, a->fb) != ESP_OK || a->size > cam_max_size() || cam_set(a->size, a->q) != ESP_OK) {
        emit_err("cam_error");
        reason = "cam_error";
        goto finish;
    }
    cam_warm_up(DEF_WARM_MS, 2);

    {
        uint8_t h[FILE_HDR_SIZE] = {0};
        memcpy(h, "VHSREC1", 8);
        put_u32(h + 8, FILE_HDR_SIZE);
        put_u32(h + 12, 1);
        put_u16(h + 16, F0_SIZES[a->size].w);
        put_u16(h + 18, F0_SIZES[a->size].h);
        h[20] = (uint8_t)a->q;
        h[21] = (uint8_t)a->xclk;
        put_u32(h + 24, a->mic ? (uint32_t)a->rate : 0);
        put_u16(h + 28, 1);
        put_u16(h + 30, 16);
        put_u64(h + 32, (uint64_t)esp_timer_get_time());
        strncpy((char *)h + 40, esp_app_get_description()->version, 15);
        ring_put(h, sizeof(h), NULL, 0);
    }
    if (xTaskCreatePinnedToCore(writer_task, "recw", 4096, NULL, 4, &s_writer, 0) != pdPASS) {
        emit_err("no_writer_task");
        reason = "no_task";
        goto finish;
    }
    writer_on = true;
    if (a->mic) {
        s_aseq = 0;
        mic_set_sink(audio_sink);
        if (mic_start(0, a->rate)) {
            mic_on = true;
        } else {
            mic_set_sink(NULL);
            emit_err("mic_busy");
        }
    }

    {
        char buf[REP_LINE_MAX];
        rep_t r;
        rep_begin(&r, buf, sizeof(buf), "rec_start");
        rep_str(&r, "name", s_name);
        rep_str(&r, "size", F0_SIZES[a->size].name);
        rep_int(&r, "q", a->q);
        rep_int(&r, "xclk", a->xclk);
        rep_int(&r, "fb", a->fb);
        rep_int(&r, "fps_cap", a->fps);
        rep_int(&r, "mic", mic_on ? 1 : 0);
        rep_int(&r, "rate", a->rate);
        rep_int(&r, "bs", a->bs);
        rep_int(&r, "ring_kb", (long long)(s_cap / 1024));
        rep_int(&r, "sync_s", a->sync_s);
        rep_str(&r, "wsrc", s_stage ? "int" : "psram");
        rep_int(&r, "secs", a->secs);
        si_rep_mem(&r);
        out_emit(&r);
    }

    int64_t t0 = esp_timer_get_time();
    int64_t win_t0 = t0;
    int64_t next_temp = t0;
    int64_t next_due = t0;
    float temp_first = si_temp_c();
    float temp_max = temp_first;
    uint32_t frames = 0, bad = 0, misses = 0, vseq = 0;
    uint32_t win_frames = 0;
    uint64_t vbytes = 0, win_vbytes = 0, win_w0 = 0;
    int64_t ts_last = 0;
    uint32_t iv_max = 0, win_iv_max = 0;
    acc_t len;
    acc_reset(&len);

    for (;;) {
        int64_t now = esp_timer_get_time();
        if (s_stop) {
            reason = s_w_errno ? "write_error" : "stop";
            break;
        }
        if (a->secs > 0 && now - t0 >= (int64_t)a->secs * 1000000) {
            break;
        }
        if (now >= next_temp) {
            float t = si_temp_c();
            if (!isnan(t) && (isnan(temp_max) || t > temp_max)) {
                temp_max = t;
            }
            if (!isnan(t) && t > SD_TEMP_LIMIT) {
                reason = "over_temp";
                break;
            }
            next_temp = now + 1000000;
        }
        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) {
            if (++misses >= 5) {
                reason = "cam_error";
                break;
            }
            continue;
        }
        misses = 0;
        int64_t ts = cam_fb_us(fb);
        if (ts_last && ts > ts_last) {
            uint32_t iv = (uint32_t)(ts - ts_last);
            if (iv > iv_max) {
                iv_max = iv;
            }
            if (iv > win_iv_max) {
                win_iv_max = iv;
            }
        }
        ts_last = ts;
        if (!jpeg_looks_whole(fb->buf, fb->len)) {
            bad++;
        }
        rec_hdr_t h = {.type = {'J', 'P', 'E', 'G'},
                       .len = (uint32_t)fb->len,
                       .t_us = (uint64_t)ts,
                       .seq = vseq++,
                       .aux = ((uint32_t)fb->width << 16) | fb->height};
        size_t flen = fb->len;
        bool ok = ring_put(&h, sizeof(h), fb->buf, fb->len);
        esp_camera_fb_return(fb);
        heap_sample();
        if (ok) {
            frames++;
            win_frames++;
            vbytes += flen;
            win_vbytes += flen;
            acc_add(&len, (uint32_t)flen);
        } else {
            s_drop_v++;
        }

        now = esp_timer_get_time();
        if (now - win_t0 >= (int64_t)DEF_REPORT_S * 1000000) {
            double secs = (now - win_t0) / 1e6;
            uint64_t wb = s_w_bytes;
            char buf[REP_LINE_MAX];
            rep_t r;
            rep_begin(&r, buf, sizeof(buf), "rec");
            rep_fix(&r, "t", (now - t0) / 1e6, 0);
            rep_fix(&r, "fps", win_frames / secs, 2);
            rep_fix(&r, "kb_avg", win_frames ? win_vbytes / 1024.0 / win_frames : 0, 1);
            rep_fix(&r, "wMBps", (wb - win_w0) / secs / 1e6, 3);
            rep_int(&r, "ring_kb", (long long)(ring_used() / 1024));
            rep_int(&r, "ring_peak_kb", (long long)(s_peak / 1024));
            rep_int(&r, "drop_v", s_drop_v);
            rep_int(&r, "drop_a", s_drop_a);
            rep_fix(&r, "wr_max_ms", s_w_win_max_us / 1000.0, 1);
            rep_fix(&r, "iv_max_ms", win_iv_max / 1000.0, 1);
            rep_int(&r, "heap_int", (long long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
            rep_int(&r, "heap_int_low", (long long)(s_heap_low / 1024));
            rep_int(&r, "psram", (long long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
            rep_fix(&r, "temp", si_temp_c(), 1);
            if (mic_on) {
                rep_fix(&r, "mic_dbfs", mic_last_rms_dbfs(), 1);
                rep_int(&r, "mic_ovf", mic_overflows());
            }
            rep_int(&r, "rssi", net_rssi());
            out_emit(&r);
            win_t0 = now;
            win_frames = 0;
            win_vbytes = 0;
            win_w0 = wb;
            win_iv_max = 0;
            s_w_win_max_us = 0;
        }
        if (a->fps > 0) {
            next_due += 1000000 / a->fps;
            if (next_due > now) {
                vTaskDelay(pdMS_TO_TICKS((next_due - now) / 1000));
            } else {
                next_due = now;
            }
        }
    }
    double rec_secs = (esp_timer_get_time() - t0) / 1e6;

    if (mic_on) {
        mic_stop();
        for (int i = 0; i < 40 && mic_running(); i++) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        mic_set_sink(NULL);
    }
    cam_close();

    // Drain the ring, then the END record, fsync and close.
    s_producers_done = true;
    xTaskNotifyGive(s_writer);
    xSemaphoreTake(s_writer_done, portMAX_DELAY);
    writer_on = false;
    s_writer = NULL;

    {
        char text[300];
        int n = snprintf(text, sizeof(text),
                         "frames=%lu drop_v=%lu bad=%lu aud_chunks=%lu aud_samples=%llu drop_a=%lu secs=%.2f "
                         "reason=%s",
                         (unsigned long)frames, (unsigned long)s_drop_v, (unsigned long)bad,
                         (unsigned long)s_aud_chunks, (unsigned long long)s_aud_samples, (unsigned long)s_drop_a,
                         rec_secs, reason);
        rec_hdr_t h = {.type = {'E', 'N', 'D', ' '},
                       .len = (uint32_t)n,
                       .t_us = (uint64_t)esp_timer_get_time(),
                       .seq = 0,
                       .aux = 0};
        uint32_t us;
        if (s_fd >= 0 && !s_w_errno) {
            mbedtls_sha256_update(&s_sha, (const uint8_t *)&h, sizeof(h));
            mbedtls_sha256_update(&s_sha, (const uint8_t *)text, (size_t)n);
            if (write_all(&h, sizeof(h), &us) && write_all(text, (size_t)n, &us)) {
                s_w_bytes += sizeof(h) + (size_t)n;
            }
        }
    }
    int64_t c0 = esp_timer_get_time();
    if (s_fd >= 0) {
        fsync(s_fd);
        close(s_fd);
        s_fd = -1;
    }
    uint32_t close_ms = (uint32_t)((esp_timer_get_time() - c0) / 1000);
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
        rep_int(&r, "frames", frames);
        rep_fix(&r, "fps", rec_secs > 0 ? frames / rec_secs : 0, 2);
        rep_fix(&r, "kb_avg", acc_avg(&len) / 1024.0, 1);
        rep_int(&r, "drop_v", s_drop_v);
        rep_int(&r, "bad", bad);
        rep_fix(&r, "iv_max_ms", iv_max / 1000.0, 1);
        rep_int(&r, "aud_chunks", s_aud_chunks);
        rep_int(&r, "aud_samples", (long long)s_aud_samples);
        rep_int(&r, "drop_a", s_drop_a);
        rep_int(&r, "mic_ovf", mic_on ? (long long)mic_overflows() : 0);
        rep_int(&r, "bytes", (long long)s_w_bytes);
        rep_fix(&r, "MBps", rec_secs > 0 ? s_w_bytes / rec_secs / 1e6 : 0, 3);
        rep_fix(&r, "temp_first", temp_first, 1);
        rep_fix(&r, "temp_max", temp_max, 1);
        rep_str(&r, "reason", reason);
        out_emit(&r);

        rep_begin(&r, buf, sizeof(buf), "rec_end2");
        rep_str(&r, "name", s_name);
        rep_int(&r, "w_calls", s_w_calls);
        rep_fix(&r, "wr_avg_ms", s_w_calls ? s_w_sum_us / 1000.0 / s_w_calls : 0, 2);
        rep_fix(&r, "wr_max_ms", s_w_max_us / 1000.0, 1);
        rep_int(&r, "wr_over100", s_w_over100);
        rep_int(&r, "wr_over250", s_w_over250);
        rep_int(&r, "sync_n", s_sync_n);
        rep_fix(&r, "sync_max_ms", s_sync_max_us / 1000.0, 1);
        rep_int(&r, "close_ms", close_ms);
        rep_int(&r, "ring_peak_kb", (long long)(s_peak / 1024));
        rep_int(&r, "heap_int_low", (long long)(s_heap_low / 1024));
        rep_int(&r, "heap_int_min_boot", (long long)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024));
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
    si_emit_mem("rec_end");
    main_done = true;

finish:
    if (writer_on) {
        // Only reached on an early failure: stop the writer before freeing.
        s_producers_done = true;
        xTaskNotifyGive(s_writer);
        xSemaphoreTake(s_writer_done, portMAX_DELAY);
        s_writer = NULL;
    }
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    if (!main_done) {
        cam_close();
        mbedtls_sha256_free(&s_sha);
    }
    heap_caps_free(s_ring);
    s_ring = NULL;
    if (s_stage) {
        heap_caps_free(s_stage);
        s_stage = NULL;
    }
    s_name[0] = '\0';
    cam_release();
    s_running = false;
    vTaskDelete(NULL);
}

bool rec_start(const rec_args_t *a)
{
    if (s_running) {
        out_msg("A recording runs. Type stop first.");
        return false;
    }
    if (!sd_mounted()) {
        out_msg("The card is not mounted (sd mount).");
        return false;
    }
    if (sd_job_busy()) {
        out_msg("A card job runs (sdbench or sdsum). Type stop first.");
        return false;
    }
    if (a->bs < 512 || a->bs % 512 != 0 || (size_t)a->ring_kb * 1024 < (size_t)a->bs * 4) {
        out_msg("bs must be a multiple of 512, and ring at least 4 x bs.");
        return false;
    }
    if (!sd_ensure_dir() || !sd_next_rec_name(s_name, sizeof(s_name))) {
        out_msg("The probe folder cannot be used.");
        return false;
    }
    if (!cam_claim("rec")) {
        out_msg("The camera is in use (%s). Type stop first.", cam_owner());
        s_name[0] = '\0';
        return false;
    }
    s_a = *a;
    s_cap = ((size_t)a->ring_kb * 1024 / (size_t)a->bs) * (size_t)a->bs;
    s_ring = heap_caps_malloc(s_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_stage = NULL;
    if (a->wsrc_int) {
        s_stage = heap_caps_aligned_alloc(4, (size_t)a->bs, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    char path[300];
    sd_probe_path(s_name, path, sizeof(path));
    s_fd = (s_ring && (s_stage || !a->wsrc_int)) ? open(path, O_WRONLY | O_CREAT | O_EXCL, 0644) : -1;
    if (s_fd < 0) {
        out_msg("Not started: %s.", !s_ring ? "no PSRAM for the ring"
                                    : (a->wsrc_int && !s_stage) ? "no internal memory for the write buffer"
                                                                : strerror(errno));
        heap_caps_free(s_ring);
        s_ring = NULL;
        if (s_stage) {
            heap_caps_free(s_stage);
            s_stage = NULL;
        }
        s_name[0] = '\0';
        cam_release();
        return false;
    }
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        s_writer_done = xSemaphoreCreateBinary();
    }
    s_prod = s_cons = s_peak = 0;
    s_producers_done = false;
    s_stop = false;
    s_drop_v = s_drop_a = s_aud_chunks = 0;
    s_aud_samples = 0;
    s_w_bytes = 0;
    s_w_calls = 0;
    s_w_sum_us = 0;
    s_w_max_us = s_w_win_max_us = 0;
    s_w_over100 = s_w_over250 = 0;
    s_sync_n = 0;
    s_sync_max_us = 0;
    s_w_errno = 0;
    s_heap_low = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    s_writer = NULL;
    mbedtls_sha256_init(&s_sha);
    mbedtls_sha256_starts(&s_sha, 0);
    s_running = true;
    if (xTaskCreatePinnedToCore(rec_task, "rec", 6144, NULL, 5, NULL, 1) != pdPASS) {
        close(s_fd);
        s_fd = -1;
        heap_caps_free(s_ring);
        s_ring = NULL;
        if (s_stage) {
            heap_caps_free(s_stage);
            s_stage = NULL;
        }
        mbedtls_sha256_free(&s_sha);
        s_name[0] = '\0';
        cam_release();
        s_running = false;
        return false;
    }
    return true;
}

void rec_stop(void)
{
    if (s_running) {
        s_stop = true;
    }
}

bool rec_running(void)
{
    return s_running;
}

bool rec_is_file(const char *name)
{
    return s_running && name && s_name[0] && strcmp(name, s_name) == 0;
}
