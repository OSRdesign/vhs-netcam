// The streams: GET /av (picture, sound and the camera's clock in one
// connection, see PROTOCOL.md) and GET /stream (plain MJPEG for browsers and
// VLC). One stream at a time; a second gets 409.
#pragma once

#include <stdbool.h>

#include "esp_http_server.h"
#include "jsonw.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { AV_KIND_AV, AV_KIND_MJPEG } av_kind_t;

typedef struct {
    bool video;
    bool audio;
    int size;      // F0_SIZES index, -1: the default (or what the recorder uses)
    int quality;   // -1: the default
    int fps;       // this client's own cap (0: the camera's cap only)
} av_params_t;

typedef struct {
    int status;           // HTTP status when refused (0 = started)
    const char *code;     // short reason ("busy", "camera_busy", ...)
    const char *message;  // English sentence
} av_refusal_t;

void av_init(void);
// Takes the request over (async). On refusal nothing is sent: the caller answers.
bool av_start(httpd_req_t *req, av_kind_t kind, const av_params_t *p, av_refusal_t *why);
bool av_busy(void);
// Ends the running stream (an END record with this reason for /av).
void av_stop(const char *reason);
// Sends an EVENT record (JSON object text) to the /av client, if one is connected.
void av_event(const char *json);
// The "stream" object of /status.
void av_status_json(jw_t *w);
// Minimum free internal RAM seen while the last or current stream ran (bytes).
size_t av_heap_low(void);

#ifdef __cplusplus
}
#endif
