#include "probe.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "args.h"
#include "config.h"
#include "cam.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mic.h"
#include "net.h"
#include "out.h"
#include "stats.h"
#include "sysinfo.h"

static volatile bool s_stop;

// One measuring window over the camera's frames.
typedef struct {
    uint32_t frames;
    uint32_t fails;     // esp_camera_fb_get() gave nothing
    uint32_t bad;       // not a whole JPEG
    uint32_t wrong;     // not the size asked for
    uint64_t bytes;
    acc_t len;          // frame sizes, bytes
    acc_t iv;           // intervals between frame timestamps, microseconds
    int64_t t_start;    // esp_timer, microseconds
    int64_t t_end;
    int64_t ts_first;   // frame timestamps
    int64_t ts_last;
} window_t;

static void window_reset(window_t *w)
{
    memset(w, 0, sizeof(*w));
    acc_reset(&w->len);
    acc_reset(&w->iv);
    w->t_start = esp_timer_get_time();
    w->t_end = w->t_start;
}

static void window_grab(window_t *w, int size_idx)
{
    camera_fb_t *fb = esp_camera_fb_get();
    w->t_end = esp_timer_get_time();
    if (!fb) {
        w->fails++;
        return;
    }
    int64_t ts = cam_fb_us(fb);
    if (w->frames > 0 && ts > w->ts_last) {
        acc_add(&w->iv, (uint32_t)(ts - w->ts_last));
    }
    if (w->frames == 0) {
        w->ts_first = ts;
    }
    w->ts_last = ts;
    w->frames++;
    w->bytes += fb->len;
    acc_add(&w->len, (uint32_t)fb->len);
    if (!jpeg_looks_whole(fb->buf, fb->len)) {
        w->bad++;
    }
    if (fb->width != F0_SIZES[size_idx].w || fb->height != F0_SIZES[size_idx].h) {
        w->wrong++;
    }
    esp_camera_fb_return(fb);
}

// Adds the window's numbers to a line.
static void window_rep(rep_t *r, const window_t *w)
{
    double secs = (w->t_end - w->t_start) / 1e6;
    rep_fix(r, "secs", secs, 2);
    rep_int(r, "frames", w->frames);
    rep_fix(r, "fps", secs > 0 ? w->frames / secs : 0, 2);
    double ts_secs = (w->ts_last - w->ts_first) / 1e6;
    rep_fix(r, "fps_ts", (w->frames > 1 && ts_secs > 0) ? (w->frames - 1) / ts_secs : 0, 2);
    rep_fix(r, "kb_avg", acc_avg(&w->len) / 1024.0, 1);
    rep_fix(r, "kb_min", w->len.n ? w->len.min / 1024.0 : 0, 1);
    rep_fix(r, "kb_max", w->len.n ? w->len.max / 1024.0 : 0, 1);
    rep_fix(r, "mbps", secs > 0 ? w->bytes * 8.0 / secs / 1e6 : 0, 2);
    rep_fix(r, "iv_ms", acc_avg(&w->iv) / 1000.0, 1);
    rep_fix(r, "iv_sd", acc_sd(&w->iv) / 1000.0, 1);
    rep_fix(r, "iv_max", w->iv.n ? w->iv.max / 1000.0 : 0, 1);
    rep_int(r, "bad", w->bad);
    rep_int(r, "wrong", w->wrong);
    rep_int(r, "fails", w->fails);
}

static void emit_err(const char *what, const char *err)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "err");
    rep_str(&r, "in", what);
    rep_str(&r, "err", err);
    out_emit(&r);
}

// ---- sweep ---------------------------------------------------------------

static sweep_args_t s_sweep;

static void sweep_task(void *arg)
{
    (void)arg;
    const sweep_args_t *a = &s_sweep;
    int64_t t0 = esp_timer_get_time();
    int runs = 0;
    si_emit_mem("sweep_start");

    for (int x = 0; x < a->n_xclk && !s_stop; x++) {
        int xclk = (int)a->xclk[x];
        if (cam_open(xclk, a->fb) != ESP_OK) {
            continue;  // the sensor line already says why
        }
        for (int si = 0; si < a->n_sizes && !s_stop; si++) {
            int size = a->sizes[si];
            for (int qi = 0; qi < a->n_q && !s_stop; qi++) {
                int q = (int)a->q[qi];
                char buf[REP_LINE_MAX];
                rep_t r;
                rep_begin(&r, buf, sizeof(buf), "fps");
                rep_int(&r, "xclk", xclk);
                rep_str(&r, "size", F0_SIZES[size].name);
                rep_int(&r, "w", F0_SIZES[size].w);
                rep_int(&r, "h", F0_SIZES[size].h);
                rep_int(&r, "q", q);
                rep_int(&r, "fb", a->fb);
                if (size > cam_max_size()) {
                    rep_str(&r, "skip", "above_sensor_max");
                    out_emit(&r);
                    continue;
                }
                if (cam_set(size, q) != ESP_OK) {
                    rep_str(&r, "skip", "set_failed");
                    out_emit(&r);
                    continue;
                }
                cam_warm_up(a->warm_ms, 2);
                window_t w;
                window_reset(&w);
                int64_t until = w.t_start + (int64_t)a->secs * 1000000;
                while (!s_stop && esp_timer_get_time() < until) {
                    window_grab(&w, size);
                }
                window_rep(&r, &w);
                if (s_stop) {
                    rep_str(&r, "cut", "stop");
                }
                si_rep_temp_up(&r);
                rep_int(&r, "heap_int", (long long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
                rep_int(&r, "psram", (long long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
                out_emit(&r);
                runs++;
            }
        }
        si_emit_mem("sweep_cam_open");
        cam_close();
    }

    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sweep_end");
    rep_int(&r, "runs", runs);
    rep_fix(&r, "secs", (esp_timer_get_time() - t0) / 1e6, 1);
    rep_str(&r, "reason", s_stop ? "stop" : "done");
    si_rep_temp_up(&r);
    out_emit(&r);
    si_emit_mem("sweep_end");
    cam_release();
    vTaskDelete(NULL);
}

bool probe_start_sweep(const sweep_args_t *a)
{
    if (!cam_claim("sweep")) {
        return false;
    }
    s_sweep = *a;
    s_stop = false;
    int combos = a->n_xclk * a->n_sizes * a->n_q;
    double est = combos * (a->secs + a->warm_ms / 1000.0 + 0.3) + a->n_xclk * 1.0;
    out_msg("Sweep: %d runs, about %d min. Type stop to end early.", combos, (int)(est / 60 + 1));
    if (xTaskCreatePinnedToCore(sweep_task, "sweep", 6144, NULL, 5, NULL, 1) != pdPASS) {
        cam_release();
        emit_err("sweep", "no_task");
        return false;
    }
    return true;
}

// ---- soak ----------------------------------------------------------------

static soak_args_t s_soak;

static void soak_task(void *arg)
{
    (void)arg;
    const soak_args_t *a = &s_soak;
    if (cam_open(a->xclk, a->fb) != ESP_OK) {
        cam_release();
        vTaskDelete(NULL);
        return;
    }
    if (a->size > cam_max_size() || cam_set(a->size, a->q) != ESP_OK) {
        emit_err("soak", "size");
        cam_close();
        cam_release();
        vTaskDelete(NULL);
        return;
    }
    cam_warm_up(DEF_WARM_MS, 2);

    int64_t t0 = esp_timer_get_time();
    int64_t until = t0 + (int64_t)a->minutes * 60 * 1000000;
    float temp_first = si_temp_c();
    float temp_max = temp_first;
    float temp_last = temp_first;
    uint64_t frames_all = 0;

    while (!s_stop && esp_timer_get_time() < until) {
        window_t w;
        window_reset(&w);
        int64_t wend = w.t_start + (int64_t)a->every * 1000000;
        while (!s_stop && esp_timer_get_time() < wend) {
            window_grab(&w, a->size);
        }
        frames_all += w.frames;
        temp_last = si_temp_c();
        if (!isnan(temp_last) && (isnan(temp_max) || temp_last > temp_max)) {
            temp_max = temp_last;
        }
        char buf[REP_LINE_MAX];
        rep_t r;
        rep_begin(&r, buf, sizeof(buf), "soak");
        rep_fix(&r, "t", (esp_timer_get_time() - t0) / 1e6, 0);
        rep_str(&r, "size", F0_SIZES[a->size].name);
        rep_int(&r, "q", a->q);
        rep_int(&r, "xclk", a->xclk);
        rep_fix(&r, "fps", (w.t_end > w.t_start) ? w.frames / ((w.t_end - w.t_start) / 1e6) : 0, 2);
        rep_fix(&r, "kb_avg", acc_avg(&w.len) / 1024.0, 1);
        rep_int(&r, "fails", w.fails);
        rep_fix(&r, "temp", temp_last, 1);
        rep_int(&r, "heap_int", (long long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
        rep_int(&r, "psram", (long long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        rep_int(&r, "rssi", net_rssi());
        if (mic_running()) {
            rep_fix(&r, "mic_dbfs", mic_last_rms_dbfs(), 1);
        }
        out_emit(&r);
    }

    double secs = (esp_timer_get_time() - t0) / 1e6;
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "soak_end");
    rep_fix(&r, "secs", secs, 0);
    rep_str(&r, "size", F0_SIZES[a->size].name);
    rep_int(&r, "q", a->q);
    rep_fix(&r, "fps", secs > 0 ? frames_all / secs : 0, 2);
    rep_fix(&r, "temp_first", temp_first, 1);
    rep_fix(&r, "temp_last", temp_last, 1);
    rep_fix(&r, "temp_max", temp_max, 1);
    rep_str(&r, "reason", s_stop ? "stop" : "done");
    out_emit(&r);
    cam_close();
    cam_release();
    vTaskDelete(NULL);
}

bool probe_start_soak(const soak_args_t *a)
{
    if (!cam_claim("soak")) {
        return false;
    }
    s_soak = *a;
    s_stop = false;
    out_msg("Soak: %d min at %s q=%d, a line every %d s. Type stop to end early.", a->minutes,
            F0_SIZES[a->size].name, a->q, a->every);
    if (xTaskCreatePinnedToCore(soak_task, "soak", 6144, NULL, 5, NULL, 1) != pdPASS) {
        cam_release();
        emit_err("soak", "no_task");
        return false;
    }
    return true;
}

void probe_stop(void)
{
    s_stop = true;
}
