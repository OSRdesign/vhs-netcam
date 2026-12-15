#include "cam.h"

#include <string.h>

#include "args.h"
#include "config.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "led.h"
#include "out.h"
#include "sysinfo.h"

static SemaphoreHandle_t s_lock;
static const char *volatile s_owner = "none";
static bool s_open;
static int s_max_idx = -1;
static int s_xclk_mhz;

// esp32-camera framesize for each F0_SIZES entry (same order as args.c).
static const framesize_t k_framesize[] = {
    FRAMESIZE_QVGA, FRAMESIZE_VGA, FRAMESIZE_SVGA, FRAMESIZE_XGA, FRAMESIZE_HD,
    FRAMESIZE_SXGA, FRAMESIZE_UXGA, FRAMESIZE_FHD, FRAMESIZE_QXGA,
};

bool cam_claim(const char *who)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = strcmp(s_owner, "none") == 0;
    if (ok) {
        s_owner = who;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

void cam_release(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_owner = "none";
    xSemaphoreGive(s_lock);
}

const char *cam_owner(void)
{
    return s_owner;
}

bool cam_is_open(void)
{
    return s_open;
}

int cam_xclk(void)
{
    return s_xclk_mhz;
}

int cam_max_size(void)
{
    return s_max_idx;
}

int64_t cam_fb_us(const camera_fb_t *fb)
{
    return (int64_t)fb->timestamp.tv_sec * 1000000 + fb->timestamp.tv_usec;
}

void cam_rep_sensor(rep_t *r)
{
    sensor_t *s = s_open ? esp_camera_sensor_get() : NULL;
    if (!s) {
        rep_str(r, "sensor", "none");
        return;
    }
    camera_sensor_info_t *info = esp_camera_sensor_get_info(&s->id);
    rep_str(r, "sensor", info ? info->name : "unknown");
    char pid[8];
    snprintf(pid, sizeof(pid), "%04x", (unsigned)s->id.PID);
    rep_str(r, "pid", pid);
}

static int size_index_for(framesize_t fs)
{
    for (int i = F0_SIZE_COUNT - 1; i >= 0; i--) {
        if (k_framesize[i] == fs) {
            return i;
        }
    }
    // A sensor maximum outside our list: the largest of ours that fits.
    for (int i = F0_SIZE_COUNT - 1; i >= 0; i--) {
        if (F0_SIZES[i].w <= resolution[fs].width && F0_SIZES[i].h <= resolution[fs].height) {
            return i;
        }
    }
    return 0;
}

esp_err_t cam_open(int xclk_mhz, int fb_count)
{
    if (s_open) {
        cam_close();
    }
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
        .xclk_freq_hz = xclk_mhz * 1000000,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_JPEG,
        // The largest size, so the frame buffers fit every size; the driver
        // lowers it to the sensor's own maximum.
        .frame_size = FRAMESIZE_QXGA,
        .jpeg_quality = DEF_QUALITY,
        .fb_count = (size_t)fb_count,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = CAMERA_GRAB_LATEST,
        .sccb_i2c_port = -1,
        .jpeg_buffer_size = 0,  // driver default: width * height / 5
    };
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = esp_camera_init(&c);
    int64_t t1 = esp_timer_get_time();

    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sensor");
    rep_int(&r, "xclk", xclk_mhz);
    rep_int(&r, "fb", fb_count);
    if (err != ESP_OK) {
        rep_str(&r, "ok", "0");
        rep_str(&r, "err", esp_err_to_name(err));
        out_emit(&r);
        return err;
    }
    s_open = true;
    s_xclk_mhz = xclk_mhz;
    led_set(true);
    sensor_t *s = esp_camera_sensor_get();
    camera_sensor_info_t *info = s ? esp_camera_sensor_get_info(&s->id) : NULL;
    s_max_idx = info ? size_index_for(info->max_size) : F0_SIZE_COUNT - 1;
    rep_str(&r, "ok", "1");
    cam_rep_sensor(&r);
    rep_str(&r, "max", F0_SIZES[s_max_idx].name);
    rep_int(&r, "init_ms", (t1 - t0) / 1000);
    si_rep_mem(&r);
    out_emit(&r);
    return ESP_OK;
}

void cam_close(void)
{
    if (!s_open) {
        return;
    }
    esp_camera_deinit();
    s_open = false;
    led_set(false);
}

esp_err_t cam_set(int size_idx, int quality)
{
    sensor_t *s = s_open ? esp_camera_sensor_get() : NULL;
    if (!s || size_idx < 0 || size_idx >= F0_SIZE_COUNT) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s->set_framesize(s, k_framesize[size_idx]) != 0) {
        return ESP_FAIL;
    }
    if (s->set_quality(s, quality) != 0) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

void cam_warm_up(int warm_ms, int min_frames)
{
    int64_t start = esp_timer_get_time();
    int frames = 0;
    for (;;) {
        int64_t ms = (esp_timer_get_time() - start) / 1000;
        if ((ms >= warm_ms && frames >= min_frames) || ms >= 5000) {
            return;
        }
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb) {
            frames++;
            esp_camera_fb_return(fb);
        }
    }
}
