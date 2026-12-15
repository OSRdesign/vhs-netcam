// The camera: one user at a time (a sweep, a soak, a stream or a snapshot).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_camera.h"
#include "esp_err.h"
#include "report.h"

#ifdef __cplusplus
extern "C" {
#endif

// Takes the camera for who ("sweep", "stream", ...). False when it is in use.
bool cam_claim(const char *who);
void cam_release(void);
// The current user, or "none".
const char *cam_owner(void);

// Starts the sensor (frame buffers sized for its largest picture) and lights
// the LED. Emits an "F0 sensor" line. Closes a camera that is already open.
esp_err_t cam_open(int xclk_mhz, int fb_count);
void cam_close(void);
bool cam_is_open(void);
// XCLK of the open camera in MHz.
int cam_xclk(void);
// Index into F0_SIZES of the sensor's largest picture (-1 before cam_open).
int cam_max_size(void);
// Sets the picture size (an F0_SIZES index) and the JPEG quality (0-63).
esp_err_t cam_set(int size_idx, int quality);
// Grabs and drops frames for at least warm_ms and at least min_frames frames
// (at most 5 s), so the next frame has the new settings.
void cam_warm_up(int warm_ms, int min_frames);
// Adds sensor=..., pid=... to a line.
void cam_rep_sensor(rep_t *r);
// Microseconds of a frame buffer's timestamp.
int64_t cam_fb_us(const camera_fb_t *fb);

#ifdef __cplusplus
}
#endif
