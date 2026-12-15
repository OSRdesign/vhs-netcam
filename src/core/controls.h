// The camera's picture controls as published by GET /controls (pure C, tested
// on the PC). One list of ids for every sensor; the ranges are the sensor's
// own (read in esp32-camera's sensor drivers), and a control a sensor lacks
// is marked absent. VHS takes the list as given and hard-codes nothing.
#pragma once

#include <stdbool.h>

#include "jsonw.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CTL_BRIGHTNESS,
    CTL_CONTRAST,
    CTL_SATURATION,
    CTL_SHARPNESS,
    CTL_DENOISE,
    CTL_AE_LEVEL,
    CTL_AEC,
    CTL_AEC2,
    CTL_AEC_VALUE,
    CTL_AGC,
    CTL_AGC_GAIN,
    CTL_AWB,
    CTL_AWB_GAIN,
    CTL_WB_MODE,
    CTL_SPECIAL_EFFECT,
    CTL_HMIRROR,
    CTL_VFLIP,
    CTL_LENC,
    CTL_BPC,
    CTL_WPC,
    CTL_RAW_GMA,
    CTL_DCW,
    CTL_COLORBAR,
    CTL_COUNT
} ctl_id_t;

typedef enum { CTL_NUMBER, CTL_SWITCH, CTL_MENU } ctl_kind_t;

typedef enum { SENSOR_OV3660, SENSOR_OV5640, SENSOR_OV2640, SENSOR_OTHER } sensor_kind_t;

typedef struct {
    const char *id;            // the key in JSON and in POST /controls
    const char *name;          // English label
    ctl_kind_t kind;
    int min, max, step, def;
    const char *const *menu;   // CTL_MENU: max - min + 1 entries
    bool present;
} ctl_desc_t;

// "OV3660" -> SENSOR_OV3660 and so on (case-insensitive); anything else SENSOR_OTHER.
sensor_kind_t ctl_sensor_kind(const char *name);
// The descriptor of control id for a sensor (a copy: ranges differ by sensor).
ctl_desc_t ctl_desc(sensor_kind_t s, ctl_id_t id);
// The id for a key, or -1.
int ctl_find(const char *key);
// True when v is allowed for this control (present, within range, on a step).
bool ctl_valid(const ctl_desc_t *d, long v);
// Writes the control list: [{"id","name","kind","min","max","step","default",
// "value","menu"?}...] for the sensor's present controls, with values[id].
// aec_max (> 0) replaces the exposure's maximum (the sensor's VTS, which
// depends on the picture size).
void ctl_json(jw_t *w, const char *key, sensor_kind_t s, const int *values, int aec_max);

#ifdef __cplusplus
}
#endif
