#include "health.h"

#include <math.h>
#include <stdio.h>

#include "av.h"
#include "cam.h"
#include "config.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mic.h"
#include "out.h"
#include "rec.h"
#include "sysinfo.h"
#include "wifi.h"

static thermal_t s_th;
static volatile th_state_t s_state = TH_OK;
static volatile float s_max = NAN;
static volatile float s_fake = NAN;
static volatile int s_stats_every;

static float read_temp(void)
{
    float f = s_fake;
    return isnan(f) ? si_temp_c() : f;
}

static void emit_stat(float t)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "stat");
    rep_fix(&r, "temp", t, 1);
    rep_int(&r, "up", (long long)(esp_timer_get_time() / 1000000));
    rep_str(&r, "thermal", th_name(s_state));
    si_rep_mem(&r);
    rep_int(&r, "rssi", wifi_rssi());
    cam_status_t cs;
    cam_status(&cs);
    char users[32];
    rep_str(&r, "cam", cam_state_name(cs.state));
    rep_str(&r, "users", cam_users_text(cs.users, users, sizeof(users)));
    rep_fix(&r, "cam_fps", cs.fps, 1);
    rep_int(&r, "mic", mic_running() ? 1 : 0);
    rep_int(&r, "stream", av_busy() ? 1 : 0);
    rep_int(&r, "rec", rec_running() ? 1 : 0);
    out_emit(&r);
}

static void health_task(void *arg)
{
    (void)arg;
    int64_t next_stat = 0;
    for (;;) {
        float t = read_temp();
        if (!isnan(t) && (isnan(s_max) || t > s_max)) {
            s_max = t;
        }
        th_state_t before = s_state;
        th_state_t now = th_update(&s_th, t);
        if (now != before) {
            s_state = now;
            cam_set_thermal(now);
            if (now == TH_PAUSE) {
                rec_stop_reason("over_temp");
            }
            char buf[REP_LINE_MAX];
            rep_t r;
            rep_begin(&r, buf, sizeof(buf), "thermal");
            rep_str(&r, "state", th_name(now));
            rep_str(&r, "was", th_name(before));
            rep_fix(&r, "temp", t, 1);
            out_emit(&r);
            char ev[128];
            snprintf(ev, sizeof(ev), "{\"event\":\"thermal\",\"state\":\"%s\",\"temp\":%.1f}", th_name(now),
                     isnan(t) ? 0.0 : (double)t);
            av_event(ev);
        }
        int every = s_stats_every;
        int64_t ms = esp_timer_get_time() / 1000;
        if (every > 0 && ms >= next_stat) {
            emit_stat(t);
            next_stat = ms + every * 1000;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void health_init(void)
{
    th_init(&s_th, TH_THROTTLE_C, TH_PAUSE_C, TH_RESUME_C, TH_HYST_C);
    xTaskCreatePinnedToCore(health_task, "health", 4608, NULL, 3, NULL, 0);
}

th_state_t health_thermal(void)
{
    return s_state;
}

float health_temp_max(void)
{
    return s_max;
}

void health_fake_temp(float c)
{
    s_fake = c;
}

void health_stats_every(int every_s)
{
    s_stats_every = every_s;
}
