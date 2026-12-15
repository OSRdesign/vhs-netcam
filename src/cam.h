// The camera service. One task owns the sensor and copies each JPEG into one
// of CAM_SLOTS PSRAM slots, so the stream, the recorder and a snapshot share
// the frames without holding the driver's buffers. The sensor runs only while
// a user wants frames; a watchdog restarts it when frames stop coming.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "controls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "policy.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    uint16_t w, h;
    int size;          // F0_SIZES index
    int64_t t_us;      // capture time (esp_timer, start of read-out) minus the video bias
    uint32_t seq;      // counted by the service from 1
    uint8_t flags;     // AV_FLAG_SIZE_CHANGED: the first frame after a size change
    int refs;          // owned by the service
} cam_frame_t;

typedef enum {
    CAM_USER_STREAM = 1,
    CAM_USER_REC = 2,
    CAM_USER_SNAP = 4,
} cam_user_t;

typedef enum {
    CAM_OK = 0,
    CAM_ERR_SIZE,          // another user runs the camera at another size or quality
    CAM_ERR_UNSUPPORTED,   // larger than the sensor
    CAM_ERR_NO_SENSOR,     // no camera found at start
} cam_err_t;

typedef enum {
    CAM_STATE_OFF,
    CAM_STATE_STARTING,
    CAM_STATE_RUNNING,
    CAM_STATE_RESTARTING,  // the watchdog restarts it
    CAM_STATE_FAILED,      // restarts failed; retried every CAM_WATCHDOG_RETRY_S
    CAM_STATE_PAUSED,      // the thermal guard stopped it
} cam_state_t;

typedef struct {
    cam_state_t state;
    const char *sensor;    // "OV3660", or "none"
    int max_size;          // F0_SIZES index of the largest size
    int size;              // current (or next) size
    int quality;
    int fps_cap;           // the setting
    double fps_cap_eff;    // after the thermal guard (0: none)
    double fps;            // published frames per second, last second
    double kb_avg;         // average frame size, last second
    uint32_t users;        // CAM_USER_* bits
    uint32_t frames;       // published since boot
    uint32_t dropped;      // no free slot
    uint32_t bad;          // not a whole JPEG, or the wrong size after a change
    uint32_t timeouts;     // no frame for 4 s
    uint32_t restarts;     // watchdog restarts
} cam_status_t;

// Starts the service; detects the sensor once (opens and closes it).
void cam_service_init(void);
bool cam_present(void);
const char *cam_sensor_name(void);
sensor_kind_t cam_sensor_kind(void);
int cam_max_size(void);

// Takes the camera for a user. size / quality < 0 keep what runs (or the defaults).
cam_err_t cam_use(cam_user_t u, int size, int quality);
void cam_unuse(cam_user_t u);
uint32_t cam_users(void);

// The newest frame with seq > after, or NULL. Hold it briefly; give it back with cam_put.
cam_frame_t *cam_latest(uint32_t after);
void cam_put(cam_frame_t *f);
// The task gets a notification (xTaskNotifyGive) at every new frame.
void cam_subscribe(TaskHandle_t t);
void cam_unsubscribe(TaskHandle_t t);

// The sequence number of the newest frame so far (0: none since start).
uint32_t cam_seq_now(void);
// Waits up to timeout_ms for a frame newer than after (returns it held, or NULL).
cam_frame_t *cam_wait(uint32_t after, int timeout_ms);

void cam_status(cam_status_t *st);
const char *cam_state_name(cam_state_t s);
const char *cam_users_text(uint32_t users, char *buf, size_t cap);

// The thermal guard's state (throttle halves the cap; pause stops the sensor).
void cam_set_thermal(th_state_t s);
// The frame-rate cap changed in the settings.
void cam_settings_changed(void);

// Picture controls: applies (when the sensor runs) and keeps the value in the
// settings. Returns false for an unknown control or a value out of range.
bool cam_control_set(int id, int value);
// Current values (user-set, else the sensor's own when known, else the default).
void cam_control_values(int *values);
// The exposure's maximum for the current size (the sensor's VTS), 0 when unknown.
int cam_aec_max(void);

// The highest frame rate measured for a size on this sensor (F0), 0 when unknown.
double cam_size_max_fps(int size);

// Test hook: puts the sensor into software standby, so frames stop and the
// watchdog has to restart it.
bool cam_debug_fault(void);
// The GDMA channels selected to the camera now ("1", "none"; two means trouble).
const char *cam_dma_channels(char *buf, size_t cap);
// Test hook: off leaves the driver's stale channel in place (F0 behaviour).
void cam_debug_dma_fix(bool on);
// How many stale camera channels were cleared since start.
int cam_stale_cleared(void);

#ifdef __cplusplus
}
#endif
