#include "cam.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "args.h"
#include "av.h"
#include "avproto.h"
#include "config.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "hal/gdma_ll.h"
#include "soc/gdma_channel.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "out.h"
#include "stats.h"
#include "store.h"
#include "sysinfo.h"

#define MAX_SUBS 4
#define SLOT_START_CAP (160 * 1024)
#define SETTLE_FRAMES 2          // frames dropped after a start or a size change
#define WARM_MS 600              // a snapshot waits this long after a start (auto exposure)

static const framesize_t k_framesize[] = {
    FRAMESIZE_QVGA, FRAMESIZE_VGA, FRAMESIZE_SVGA, FRAMESIZE_XGA, FRAMESIZE_HD,
    FRAMESIZE_SXGA, FRAMESIZE_UXGA, FRAMESIZE_FHD, FRAMESIZE_QXGA,
};

// F0, OV3660 at XCLK 20 MHz, quality 12: frames per second per size.
static const double k_ov3660_fps[] = {27.8, 25.2, 25.6, 27.8, 17.4, 14.7, 13.9, 17.4, 11.1};

static SemaphoreHandle_t s_lock;       // users, requests, the sensor
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;   // slots
static cam_frame_t s_slots[CAM_SLOTS];
static int s_latest = -1;
static uint32_t s_seq;
static TaskHandle_t s_task;
static TaskHandle_t s_subs[MAX_SUBS];

static volatile uint32_t s_users;
static int s_size;
static int s_quality;
static volatile bool s_req_pending;
static volatile th_state_t s_thermal;
static volatile bool s_settings_changed;
static volatile cam_state_t s_state = CAM_STATE_OFF;
static bool s_open;
static int64_t s_open_t;

static bool s_present;
static char s_sensor[12] = "none";
static sensor_kind_t s_kind = SENSOR_OTHER;
static int s_max_idx = -1;
static int s_known[CTL_COUNT];     // the sensor's own values, read at the last start
static bool s_known_ok;
static int s_aec_max;

// Statistics
static volatile uint32_t s_frames, s_dropped, s_bad, s_timeouts, s_restarts;
static volatile double s_fps, s_kb_avg;
static volatile double s_cap_eff;
static volatile bool s_dma_fix = true;   // test hook: "test dmafix off"
static volatile int s_stale_cleared;     // leftover camera DMA channels cleared

// ---- slots ------------------------------------------------------------------

cam_frame_t *cam_latest(uint32_t after)
{
    cam_frame_t *f = NULL;
    portENTER_CRITICAL(&s_mux);
    if (s_latest >= 0 && s_slots[s_latest].seq > after) {
        f = &s_slots[s_latest];
        f->refs++;
    }
    portEXIT_CRITICAL(&s_mux);
    return f;
}

void cam_put(cam_frame_t *f)
{
    if (!f) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    if (f->refs > 0) {
        f->refs--;
    }
    portEXIT_CRITICAL(&s_mux);
}

void cam_subscribe(TaskHandle_t t)
{
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < MAX_SUBS; i++) {
        if (s_subs[i] == t) {
            break;
        }
        if (!s_subs[i]) {
            s_subs[i] = t;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

void cam_unsubscribe(TaskHandle_t t)
{
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < MAX_SUBS; i++) {
        if (s_subs[i] == t) {
            s_subs[i] = NULL;
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

cam_frame_t *cam_wait(uint32_t after, int timeout_ms)
{
    int64_t end = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        cam_frame_t *f = cam_latest(after);
        if (f || esp_timer_get_time() >= end) {
            return f;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// A slot no one holds and that is not the latest; NULL when all are busy.
static cam_frame_t *free_slot(void)
{
    cam_frame_t *f = NULL;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < CAM_SLOTS; i++) {
        if (i != s_latest && s_slots[i].refs == 0) {
            f = &s_slots[i];
            f->refs = 1;   // the service's own hold while it fills the slot
            break;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    return f;
}

static void publish(cam_frame_t *f)
{
    TaskHandle_t subs[MAX_SUBS];
    portENTER_CRITICAL(&s_mux);
    f->seq = ++s_seq;
    f->refs = 0;
    s_latest = (int)(f - s_slots);
    memcpy(subs, s_subs, sizeof(subs));
    portEXIT_CRITICAL(&s_mux);
    for (int i = 0; i < MAX_SUBS; i++) {
        if (subs[i]) {
            xTaskNotifyGive(subs[i]);
        }
    }
}

// The camera stopped: its last frame is not "the latest" any more (a new
// user must not get an old picture). Holders keep theirs.
static void forget_latest(void)
{
    portENTER_CRITICAL(&s_mux);
    s_latest = -1;
    portEXIT_CRITICAL(&s_mux);
}

uint32_t cam_seq_now(void)
{
    portENTER_CRITICAL(&s_mux);
    uint32_t v = s_seq;
    portEXIT_CRITICAL(&s_mux);
    return v;
}

static void abandon(cam_frame_t *f)
{
    portENTER_CRITICAL(&s_mux);
    f->refs = 0;
    portEXIT_CRITICAL(&s_mux);
}

// ---- the sensor ---------------------------------------------------------------

static void emit_cam(const char *kind, const char *key, const char *val)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), kind);
    if (key) {
        rep_str(&r, key, val);
    }
    rep_str(&r, "state", cam_state_name(s_state));
    rep_int(&r, "timeouts", s_timeouts);
    rep_int(&r, "restarts", s_restarts);
    char ch[16];
    rep_str(&r, "dma", cam_dma_channels(ch, sizeof(ch)));
    si_rep_mem(&r);
    out_emit(&r);
}

static void read_sensor_values(sensor_t *s)
{
    const camera_status_t *st = &s->status;
    s_known[CTL_BRIGHTNESS] = st->brightness;
    s_known[CTL_CONTRAST] = st->contrast;
    s_known[CTL_SATURATION] = st->saturation;
    s_known[CTL_SHARPNESS] = st->sharpness;
    s_known[CTL_DENOISE] = st->denoise;
    s_known[CTL_AE_LEVEL] = st->ae_level;
    s_known[CTL_AEC] = st->aec;
    s_known[CTL_AEC2] = st->aec2;
    s_known[CTL_AEC_VALUE] = st->aec_value;
    s_known[CTL_AGC] = st->agc;
    s_known[CTL_AGC_GAIN] = st->agc_gain;
    s_known[CTL_AWB] = st->awb;
    s_known[CTL_AWB_GAIN] = st->awb_gain;
    s_known[CTL_WB_MODE] = st->wb_mode;
    s_known[CTL_SPECIAL_EFFECT] = st->special_effect;
    s_known[CTL_HMIRROR] = st->hmirror;
    s_known[CTL_VFLIP] = st->vflip;
    s_known[CTL_LENC] = st->lenc;
    s_known[CTL_BPC] = st->bpc;
    s_known[CTL_WPC] = st->wpc;
    s_known[CTL_RAW_GMA] = st->raw_gma;
    s_known[CTL_DCW] = st->dcw;
    s_known[CTL_COLORBAR] = st->colorbar;
    s_known_ok = true;
}

static int apply_control(sensor_t *s, int id, int v)
{
    switch (id) {
    case CTL_BRIGHTNESS: return s->set_brightness ? s->set_brightness(s, v) : -1;
    case CTL_CONTRAST: return s->set_contrast ? s->set_contrast(s, v) : -1;
    case CTL_SATURATION: return s->set_saturation ? s->set_saturation(s, v) : -1;
    case CTL_SHARPNESS: return s->set_sharpness ? s->set_sharpness(s, v) : -1;
    case CTL_DENOISE: return s->set_denoise ? s->set_denoise(s, v) : -1;
    case CTL_AE_LEVEL: return s->set_ae_level ? s->set_ae_level(s, v) : -1;
    case CTL_AEC: return s->set_exposure_ctrl ? s->set_exposure_ctrl(s, v) : -1;
    case CTL_AEC2: return s->set_aec2 ? s->set_aec2(s, v) : -1;
    case CTL_AEC_VALUE: return s->set_aec_value ? s->set_aec_value(s, v) : -1;
    case CTL_AGC: return s->set_gain_ctrl ? s->set_gain_ctrl(s, v) : -1;
    case CTL_AGC_GAIN: return s->set_agc_gain ? s->set_agc_gain(s, v) : -1;
    case CTL_AWB: return s->set_whitebal ? s->set_whitebal(s, v) : -1;
    case CTL_AWB_GAIN: return s->set_awb_gain ? s->set_awb_gain(s, v) : -1;
    case CTL_WB_MODE: return s->set_wb_mode ? s->set_wb_mode(s, v) : -1;
    case CTL_SPECIAL_EFFECT: return s->set_special_effect ? s->set_special_effect(s, v) : -1;
    case CTL_HMIRROR: return s->set_hmirror ? s->set_hmirror(s, v) : -1;
    case CTL_VFLIP: return s->set_vflip ? s->set_vflip(s, v) : -1;
    case CTL_LENC: return s->set_lenc ? s->set_lenc(s, v) : -1;
    case CTL_BPC: return s->set_bpc ? s->set_bpc(s, v) : -1;
    case CTL_WPC: return s->set_wpc ? s->set_wpc(s, v) : -1;
    case CTL_RAW_GMA: return s->set_raw_gma ? s->set_raw_gma(s, v) : -1;
    case CTL_DCW: return s->set_dcw ? s->set_dcw(s, v) : -1;
    case CTL_COLORBAR: return s->set_colorbar ? s->set_colorbar(s, v) : -1;
    default: return -1;
    }
}

static int read_aec_max(sensor_t *s)
{
    if ((s_kind == SENSOR_OV3660 || s_kind == SENSOR_OV5640) && s->get_reg) {
        int v = s->get_reg(s, 0x380e, 0xffff);   // VTS: the exposure cannot exceed it
        if (v > 0 && v < 65536) {
            return v;
        }
    }
    return 0;
}

static int size_index_for(framesize_t fs)
{
    for (int i = F0_SIZE_COUNT - 1; i >= 0; i--) {
        if (k_framesize[i] == fs) {
            return i;
        }
    }
    for (int i = F0_SIZE_COUNT - 1; i >= 0; i--) {
        if (F0_SIZES[i].w <= resolution[fs].width && F0_SIZES[i].h <= resolution[fs].height) {
            return i;
        }
    }
    return 0;
}

// The camera driver's stop frees its GDMA channel but leaves that channel
// selected to the camera peripheral (LCD_CAM) with its descriptor link still
// armed. When the next start gets another channel (because a driver that came
// and went meanwhile, the SD card's SPI bus or a microphone channel, changed
// which one is lowest free), two channels follow the camera: the new one gets
// no frames and the old one may write into freed memory. This was the F0
// "no frames after camera and microphone ran together until reset". Clear
// any such leftover after every stop (nothing else here uses LCD_CAM).
static void release_stale_cam_dma(void)
{
    if (!s_dma_fix) {
        return;
    }
    for (int ch = 0; ch < SOC_GDMA_PAIRS_PER_GROUP; ch++) {
        if (GDMA.channel[ch].in.peri_sel.sel == SOC_GDMA_TRIG_PERIPH_LCD0) {
            gdma_ll_rx_stop(&GDMA, ch);
            gdma_ll_rx_enable_interrupt(&GDMA, ch, UINT32_MAX, false);
            gdma_ll_rx_disconnect_from_periph(&GDMA, ch);
            gdma_ll_rx_reset_channel(&GDMA, ch);
            s_stale_cleared++;
        }
    }
}

const char *cam_dma_channels(char *buf, size_t cap)
{
    size_t n = 0;
    buf[0] = '\0';
    for (int ch = 0; ch < SOC_GDMA_PAIRS_PER_GROUP && n + 3 < cap; ch++) {
        if (GDMA.channel[ch].in.peri_sel.sel == SOC_GDMA_TRIG_PERIPH_LCD0) {
            n += snprintf(buf + n, cap - n, "%s%d", n ? "," : "", ch);
        }
    }
    if (!n) {
        snprintf(buf, cap, "none");
    }
    return buf;
}

void cam_debug_dma_fix(bool on)
{
    s_dma_fix = on;
}

int cam_stale_cleared(void)
{
    return s_stale_cleared;
}

// Starts the driver at the largest size (its buffers then fit every size).
static esp_err_t open_sensor(void)
{
    camera_config_t c = {
        .pin_pwdn = CAM_PIN_PWDN,
        .pin_reset = CAM_PIN_RESET,
        .pin_xclk = CAM_PIN_XCLK,
        .pin_sccb_sda = CAM_PIN_SIOD,
        .pin_sccb_scl = CAM_PIN_SIOC,
        .pin_d7 = CAM_PIN_D7,
        .pin_d6 = CAM_PIN_D6,
        .pin_d5 = CAM_PIN_D5,
        .pin_d4 = CAM_PIN_D4,
        .pin_d3 = CAM_PIN_D3,
        .pin_d2 = CAM_PIN_D2,
        .pin_d1 = CAM_PIN_D1,
        .pin_d0 = CAM_PIN_D0,
        .pin_vsync = CAM_PIN_VSYNC,
        .pin_href = CAM_PIN_HREF,
        .pin_pclk = CAM_PIN_PCLK,
        .xclk_freq_hz = CAM_XCLK_MHZ * 1000000,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_JPEG,
        // The largest size, so the driver's buffers fit every size; the driver
        // lowers it to the sensor's own maximum.
        .frame_size = FRAMESIZE_QXGA,
        .jpeg_quality = s_quality > 0 ? s_quality : DEF_QUALITY,
        .fb_count = CAM_FB_COUNT,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = CAMERA_GRAB_LATEST,
        .sccb_i2c_port = -1,
        .jpeg_buffer_size = 0,
    };
    release_stale_cam_dma();   // the camera is closed: any channel still selected is stale
    esp_err_t err = esp_camera_init(&c);
    if (err != ESP_OK) {
        release_stale_cam_dma();
        return err;
    }
    sensor_t *s = esp_camera_sensor_get();
    if (!s) {
        esp_camera_deinit();
        release_stale_cam_dma();
        return ESP_FAIL;
    }
    camera_sensor_info_t *info = esp_camera_sensor_get_info(&s->id);
    if (info) {
        snprintf(s_sensor, sizeof(s_sensor), "%s", info->name);
        s_max_idx = size_index_for(info->max_size);
    } else {
        snprintf(s_sensor, sizeof(s_sensor), "PID%04x", (unsigned)s->id.PID);
        s_max_idx = F0_SIZE_COUNT - 1;
    }
    s_kind = ctl_sensor_kind(s_sensor);
    read_sensor_values(s);
    return ESP_OK;
}

// Applies the size, quality and the user-set controls to a started sensor.
static void configure_sensor(void)
{
    sensor_t *s = esp_camera_sensor_get();
    if (!s) {
        return;
    }
    int size = s_size <= s_max_idx ? s_size : s_max_idx;
    s->set_framesize(s, k_framesize[size]);
    s->set_quality(s, s_quality);
    settings_t *st = store();
    for (int i = 0; i < CTL_COUNT; i++) {
        if (st->ctl_set & (1u << i)) {
            ctl_desc_t d = ctl_desc(s_kind, (ctl_id_t)i);
            if (ctl_valid(&d, st->ctl[i]) || i == CTL_AEC_VALUE) {
                apply_control(s, i, st->ctl[i]);
            }
        }
    }
    s_aec_max = read_aec_max(s);
}

static void close_sensor(void)
{
    if (s_open) {
        esp_camera_deinit();
        release_stale_cam_dma();
        s_open = false;
    }
}

// ---- the task -------------------------------------------------------------------

static double effective_cap(void)
{
    int cap = store()->fps_cap;
    if (s_thermal == TH_THROTTLE) {
        // N17: halve the cap; with no cap, half the size's measured rate.
        double base = cap > 0 ? cap : (cam_size_max_fps(s_size) > 0 ? cam_size_max_fps(s_size) : 20.0);
        return base / 2.0;
    }
    return cap;
}

static void cam_task(void *arg)
{
    (void)arg;
    int settle = 0;
    bool size_changed_flag = false;
    int fail_streak = 0;
    int64_t retry_at = 0;
    rategate_t gate;
    rg_init(&gate, effective_cap());
    int64_t win_t0 = esp_timer_get_time();
    uint32_t win_frames = 0;
    uint64_t win_bytes = 0;

    for (;;) {
        bool want = s_users != 0 && s_present;
        if (want && s_thermal == TH_PAUSE) {
            if (s_open) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                close_sensor();
                xSemaphoreGive(s_lock);
                emit_cam("cam", "event", "thermal_pause");
            }
            s_state = CAM_STATE_PAUSED;
            forget_latest();
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            continue;
        }
        if (!want) {
            if (s_open) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                close_sensor();
                xSemaphoreGive(s_lock);
            }
            s_state = CAM_STATE_OFF;
            forget_latest();
            fail_streak = 0;
            retry_at = 0;   // a new user gets a fresh attempt
            s_fps = 0;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }
        if (!s_open) {
            int64_t now = esp_timer_get_time();
            if (now < retry_at) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
                continue;
            }
            if (s_state != CAM_STATE_RESTARTING && s_state != CAM_STATE_FAILED) {
                s_state = CAM_STATE_STARTING;
            }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            esp_err_t e = open_sensor();
            if (e == ESP_OK) {
                s_open = true;
                s_open_t = esp_timer_get_time();
                s_req_pending = false;
                configure_sensor();
            }
            xSemaphoreGive(s_lock);
            if (e != ESP_OK) {
                fail_streak++;
                s_state = fail_streak >= 3 ? CAM_STATE_FAILED : CAM_STATE_RESTARTING;
                retry_at = esp_timer_get_time() + (fail_streak >= 3 ? CAM_WATCHDOG_RETRY_S * 1000000LL : 1000000LL);
                emit_cam("cam", "event", "start_failed");
                continue;
            }
            settle = SETTLE_FRAMES;
            size_changed_flag = true;
            rg_init(&gate, effective_cap());
            if (s_state == CAM_STATE_RESTARTING || s_state == CAM_STATE_FAILED) {
                emit_cam("cam", "event", "restarted");
            }
            s_state = CAM_STATE_RUNNING;
        }
        if (s_req_pending) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_req_pending = false;
            configure_sensor();
            xSemaphoreGive(s_lock);
            settle = SETTLE_FRAMES;
            size_changed_flag = true;
            char ev[96];
            snprintf(ev, sizeof(ev), "{\"event\":\"size\",\"size\":\"%s\",\"w\":%u,\"h\":%u,\"quality\":%d}",
                     F0_SIZES[s_size].name, F0_SIZES[s_size].w, F0_SIZES[s_size].h, s_quality);
            av_event(ev);
        }
        if (s_settings_changed) {
            s_settings_changed = false;
            rg_set_fps(&gate, effective_cap());
        }
        s_cap_eff = effective_cap();

        camera_fb_t *fb = esp_camera_fb_get();   // waits up to 4 s
        if (!fb) {
            // The watchdog: no frame for 4 s. Close and start the sensor again
            // (its start resets it); after 3 failures in a row retry every
            // CAM_WATCHDOG_RETRY_S.
            s_timeouts++;
            s_restarts++;
            fail_streak++;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            close_sensor();
            xSemaphoreGive(s_lock);
            s_state = fail_streak >= 3 ? CAM_STATE_FAILED : CAM_STATE_RESTARTING;
            retry_at = fail_streak >= 3 ? esp_timer_get_time() + CAM_WATCHDOG_RETRY_S * 1000000LL : 0;
            emit_cam("cam", "event", "timeout");
            av_event("{\"event\":\"camera\",\"state\":\"restarting\",\"reason\":\"no_frames\"}");
            continue;
        }
        if (fail_streak) {
            fail_streak = 0;
            av_event("{\"event\":\"camera\",\"state\":\"running\"}");
        }
        uint16_t w = 0, h = 0;
        bool good = jpeg_looks_whole(fb->buf, fb->len) && jpeg_dims(fb->buf, fb->len, &w, &h);
        const f0_size_t *want_sz = &F0_SIZES[s_size];
        if (!good || w != want_sz->w || h != want_sz->h) {
            s_bad++;
            esp_camera_fb_return(fb);
            continue;
        }
        if (settle > 0) {
            settle--;
            esp_camera_fb_return(fb);
            continue;
        }
        int64_t ts = (int64_t)fb->timestamp.tv_sec * 1000000 + fb->timestamp.tv_usec - store()->video_bias_us;
        if (!rg_accept(&gate, ts)) {
            esp_camera_fb_return(fb);
            continue;
        }
        cam_frame_t *slot = free_slot();
        if (!slot) {
            s_dropped++;
            esp_camera_fb_return(fb);
            continue;
        }
        if (slot->cap < fb->len) {
            size_t cap = fb->len + 16 * 1024;
            uint8_t *nb = heap_caps_realloc(slot->buf, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!nb) {
                abandon(slot);
                s_dropped++;
                esp_camera_fb_return(fb);
                continue;
            }
            slot->buf = nb;
            slot->cap = cap;
        }
        memcpy(slot->buf, fb->buf, fb->len);
        slot->len = fb->len;
        slot->w = w;
        slot->h = h;
        slot->size = s_size;
        slot->t_us = ts;
        slot->flags = size_changed_flag ? AV_FLAG_SIZE_CHANGED : 0;
        size_changed_flag = false;
        esp_camera_fb_return(fb);
        publish(slot);
        s_frames++;
        win_frames++;
        win_bytes += slot->len;
        int64_t now = esp_timer_get_time();
        if (now - win_t0 >= 1000000) {
            double secs = (now - win_t0) / 1e6;
            s_fps = win_frames / secs;
            s_kb_avg = win_frames ? win_bytes / 1024.0 / win_frames : 0;
            win_t0 = now;
            win_frames = 0;
            win_bytes = 0;
        }
    }
}

// ---- public -------------------------------------------------------------------------

void cam_service_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    settings_t *st = store();
    s_size = st->size;
    s_quality = st->quality;
    for (int i = 0; i < CAM_SLOTS; i++) {
        s_slots[i].buf = heap_caps_malloc(SLOT_START_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_slots[i].cap = s_slots[i].buf ? SLOT_START_CAP : 0;
    }
    // Detect the sensor once at start: its name, sizes and own control values.
    int64_t t0 = esp_timer_get_time();
    esp_err_t e = open_sensor();
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sensor");
    rep_int(&r, "xclk", CAM_XCLK_MHZ);
    if (e == ESP_OK) {
        s_present = true;
        if (s_size > s_max_idx) {
            s_size = s_max_idx;
        }
        configure_sensor();
        esp_camera_deinit();
        release_stale_cam_dma();
        rep_str(&r, "ok", "1");
        rep_str(&r, "sensor", s_sensor);
        rep_str(&r, "max", F0_SIZES[s_max_idx].name);
        rep_int(&r, "init_ms", (esp_timer_get_time() - t0) / 1000);
    } else {
        rep_str(&r, "ok", "0");
        rep_str(&r, "err", esp_err_to_name(e));
    }
    si_rep_mem(&r);
    out_emit(&r);
    xTaskCreatePinnedToCore(cam_task, "cam", 4096, NULL, 6, &s_task, 1);
}

bool cam_present(void)
{
    return s_present;
}

const char *cam_sensor_name(void)
{
    return s_sensor;
}

sensor_kind_t cam_sensor_kind(void)
{
    return s_kind;
}

int cam_max_size(void)
{
    return s_max_idx;
}

cam_err_t cam_use(cam_user_t u, int size, int quality)
{
    if (!s_present) {
        return CAM_ERR_NO_SENSOR;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t others = s_users & ~(uint32_t)u;
    if (size < 0) {
        size = others ? s_size : store()->size;
    }
    if (quality < 0) {
        quality = others ? s_quality : store()->quality;
    }
    if (size > s_max_idx) {
        xSemaphoreGive(s_lock);
        return CAM_ERR_UNSUPPORTED;
    }
    if (others && (size != s_size || quality != s_quality)) {
        xSemaphoreGive(s_lock);
        return CAM_ERR_SIZE;
    }
    s_users |= (uint32_t)u;
    if (size != s_size || quality != s_quality) {
        s_size = size;
        s_quality = quality;
        if (s_open) {
            s_req_pending = true;
        }
    }
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_task);
    return CAM_OK;
}

void cam_unuse(cam_user_t u)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_users &= ~(uint32_t)u;
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_task);
}

uint32_t cam_users(void)
{
    return s_users;
}

void cam_status(cam_status_t *st)
{
    st->state = s_state;
    st->sensor = s_present ? s_sensor : "none";
    st->max_size = s_max_idx;
    st->size = s_size;
    st->quality = s_quality;
    st->fps_cap = store()->fps_cap;
    st->fps_cap_eff = s_cap_eff;
    st->fps = s_state == CAM_STATE_RUNNING ? s_fps : 0;
    st->kb_avg = s_kb_avg;
    st->users = s_users;
    st->frames = s_frames;
    st->dropped = s_dropped;
    st->bad = s_bad;
    st->timeouts = s_timeouts;
    st->restarts = s_restarts;
}

const char *cam_state_name(cam_state_t s)
{
    switch (s) {
    case CAM_STATE_STARTING: return "starting";
    case CAM_STATE_RUNNING: return "running";
    case CAM_STATE_RESTARTING: return "restarting";
    case CAM_STATE_FAILED: return "failed";
    case CAM_STATE_PAUSED: return "paused";
    default: return "off";
    }
}

const char *cam_users_text(uint32_t users, char *buf, size_t cap)
{
    snprintf(buf, cap, "%s%s%s%s", users & CAM_USER_STREAM ? "stream," : "", users & CAM_USER_REC ? "rec," : "",
             users & CAM_USER_SNAP ? "snapshot," : "", users ? "" : "none");
    size_t n = strlen(buf);
    if (n && buf[n - 1] == ',') {
        buf[n - 1] = '\0';
    }
    return buf;
}

void cam_set_thermal(th_state_t s)
{
    if (s_thermal != s) {
        s_thermal = s;
        s_settings_changed = true;
        if (s_task) {
            xTaskNotifyGive(s_task);
        }
    }
}

void cam_settings_changed(void)
{
    s_settings_changed = true;
}

bool cam_control_set(int id, int value)
{
    if (id < 0 || id >= CTL_COUNT) {
        return false;
    }
    ctl_desc_t d = ctl_desc(s_kind, (ctl_id_t)id);
    if (id == CTL_AEC_VALUE && s_aec_max > 0) {
        d.max = s_aec_max;
    }
    if (!ctl_valid(&d, value)) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_open) {
        sensor_t *s = esp_camera_sensor_get();
        if (s) {
            apply_control(s, id, value);
        }
    }
    settings_t *st = store();
    st->ctl[id] = value;
    st->ctl_set |= 1u << id;
    xSemaphoreGive(s_lock);
    store_save();
    return true;
}

void cam_control_values(int *values)
{
    settings_t *st = store();
    for (int i = 0; i < CTL_COUNT; i++) {
        if (st->ctl_set & (1u << i)) {
            values[i] = st->ctl[i];
        } else if (s_known_ok) {
            values[i] = s_known[i];
        } else {
            values[i] = ctl_desc(s_kind, (ctl_id_t)i).def;
        }
    }
}

int cam_aec_max(void)
{
    return s_aec_max;
}

double cam_size_max_fps(int size)
{
    if (s_kind == SENSOR_OV3660 && size >= 0 && size < (int)(sizeof(k_ov3660_fps) / sizeof(k_ov3660_fps[0]))) {
        return k_ov3660_fps[size];
    }
    return 0;
}

bool cam_debug_fault(void)
{
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_open && (s_kind == SENSOR_OV3660 || s_kind == SENSOR_OV5640)) {
        sensor_t *s = esp_camera_sensor_get();
        // SYSTEM CTROL0 (0x3008) bit 6: software power down. The next start's
        // sensor reset clears it.
        ok = s && s->set_reg && s->set_reg(s, 0x3008, 0x40, 0x40) == 0;
    }
    xSemaphoreGive(s_lock);
    return ok;
}
