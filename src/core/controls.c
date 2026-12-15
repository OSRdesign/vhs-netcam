#include "controls.h"

#include <ctype.h>
#include <string.h>

static const char *const k_wb_menu[] = {"Auto", "Sunny", "Cloudy", "Office", "Home"};
static const char *const k_effect_menu[] = {"None", "Negative", "Grayscale", "Red tint",
                                            "Green tint", "Blue tint", "Sepia"};

// The OV3660 (and OV5640) ranges [F esp32-camera sensors/ov3660.c, ov5640.c].
static const ctl_desc_t k_ov3660[CTL_COUNT] = {
    [CTL_BRIGHTNESS] = {"brightness", "Brightness", CTL_NUMBER, -3, 3, 1, 0, NULL, true},
    [CTL_CONTRAST] = {"contrast", "Contrast", CTL_NUMBER, -3, 3, 1, 0, NULL, true},
    [CTL_SATURATION] = {"saturation", "Saturation", CTL_NUMBER, -4, 4, 1, 0, NULL, true},
    [CTL_SHARPNESS] = {"sharpness", "Sharpness", CTL_NUMBER, -3, 3, 1, 0, NULL, true},
    [CTL_DENOISE] = {"denoise", "Noise reduction", CTL_NUMBER, 0, 8, 1, 0, NULL, true},
    [CTL_AE_LEVEL] = {"ae_level", "Exposure level", CTL_NUMBER, -5, 5, 1, 0, NULL, true},
    [CTL_AEC] = {"aec", "Auto exposure", CTL_SWITCH, 0, 1, 1, 1, NULL, true},
    [CTL_AEC2] = {"aec2", "Auto exposure (DSP)", CTL_SWITCH, 0, 1, 1, 0, NULL, true},
    [CTL_AEC_VALUE] = {"aec_value", "Exposure", CTL_NUMBER, 0, 1200, 1, 300, NULL, true},
    [CTL_AGC] = {"agc", "Auto gain", CTL_SWITCH, 0, 1, 1, 1, NULL, true},
    [CTL_AGC_GAIN] = {"agc_gain", "Gain", CTL_NUMBER, 0, 64, 1, 0, NULL, true},
    [CTL_AWB] = {"awb", "Auto white balance", CTL_SWITCH, 0, 1, 1, 1, NULL, true},
    [CTL_AWB_GAIN] = {"awb_gain", "White balance gain", CTL_SWITCH, 0, 1, 1, 1, NULL, true},
    [CTL_WB_MODE] = {"wb_mode", "White balance", CTL_MENU, 0, 4, 1, 0, k_wb_menu, true},
    [CTL_SPECIAL_EFFECT] = {"special_effect", "Effect", CTL_MENU, 0, 6, 1, 0, k_effect_menu, true},
    [CTL_HMIRROR] = {"hmirror", "Mirror", CTL_SWITCH, 0, 1, 1, 0, NULL, true},
    [CTL_VFLIP] = {"vflip", "Flip", CTL_SWITCH, 0, 1, 1, 0, NULL, true},
    [CTL_LENC] = {"lenc", "Lens correction", CTL_SWITCH, 0, 1, 1, 1, NULL, true},
    [CTL_BPC] = {"bpc", "Black pixel correction", CTL_SWITCH, 0, 1, 1, 0, NULL, true},
    [CTL_WPC] = {"wpc", "White pixel correction", CTL_SWITCH, 0, 1, 1, 1, NULL, true},
    [CTL_RAW_GMA] = {"raw_gma", "Gamma", CTL_SWITCH, 0, 1, 1, 1, NULL, true},
    [CTL_DCW] = {"dcw", "Downsize", CTL_SWITCH, 0, 1, 1, 1, NULL, true},
    [CTL_COLORBAR] = {"colorbar", "Test pattern", CTL_SWITCH, 0, 1, 1, 0, NULL, true},
};

sensor_kind_t ctl_sensor_kind(const char *name)
{
    if (!name) {
        return SENSOR_OTHER;
    }
    char up[16];
    size_t i = 0;
    for (; name[i] && i < sizeof(up) - 1; i++) {
        up[i] = (char)toupper((unsigned char)name[i]);
    }
    up[i] = '\0';
    if (strcmp(up, "OV3660") == 0) {
        return SENSOR_OV3660;
    }
    if (strcmp(up, "OV5640") == 0) {
        return SENSOR_OV5640;
    }
    if (strcmp(up, "OV2640") == 0) {
        return SENSOR_OV2640;
    }
    return SENSOR_OTHER;
}

ctl_desc_t ctl_desc(sensor_kind_t s, ctl_id_t id)
{
    ctl_desc_t d = k_ov3660[id];
    switch (s) {
    case SENSOR_OV3660:
    case SENSOR_OV5640:
        break;
    case SENSOR_OV2640:
        // [F sensors/ov2640.c]: five levels for these, gain up to 30, no
        // sharpness or noise-reduction control.
        if (id == CTL_BRIGHTNESS || id == CTL_CONTRAST || id == CTL_SATURATION || id == CTL_AE_LEVEL) {
            d.min = -2;
            d.max = 2;
        } else if (id == CTL_AGC_GAIN) {
            d.max = 30;
        } else if (id == CTL_SHARPNESS || id == CTL_DENOISE) {
            d.present = false;
        }
        break;
    default:
        // An unknown sensor: the switches and menus only.
        if (d.kind == CTL_NUMBER) {
            d.present = false;
        }
        break;
    }
    return d;
}

int ctl_find(const char *key)
{
    if (!key) {
        return -1;
    }
    for (int i = 0; i < CTL_COUNT; i++) {
        if (strcmp(k_ov3660[i].id, key) == 0) {
            return i;
        }
    }
    return -1;
}

bool ctl_valid(const ctl_desc_t *d, long v)
{
    if (!d->present || v < d->min || v > d->max) {
        return false;
    }
    return d->step <= 1 || (v - d->min) % d->step == 0;
}

static const char *kind_name(ctl_kind_t k)
{
    switch (k) {
    case CTL_SWITCH: return "switch";
    case CTL_MENU: return "menu";
    default: return "number";
    }
}

void ctl_json(jw_t *w, const char *key, sensor_kind_t s, const int *values, int aec_max)
{
    jw_arr(w, key);
    for (int i = 0; i < CTL_COUNT; i++) {
        ctl_desc_t d = ctl_desc(s, (ctl_id_t)i);
        if (!d.present) {
            continue;
        }
        if (i == CTL_AEC_VALUE && aec_max > 0) {
            d.max = aec_max;
            if (d.def > d.max) {
                d.def = d.max;
            }
        }
        jw_obj(w, NULL);
        jw_str(w, "id", d.id);
        jw_str(w, "name", d.name);
        jw_str(w, "kind", kind_name(d.kind));
        jw_int(w, "min", d.min);
        jw_int(w, "max", d.max);
        jw_int(w, "step", d.step);
        jw_int(w, "default", d.def);
        jw_int(w, "value", values ? values[i] : d.def);
        if (d.kind == CTL_MENU && d.menu) {
            jw_arr(w, "menu");
            for (int m = 0; m <= d.max - d.min; m++) {
                jw_str(w, NULL, d.menu[m]);
            }
            jw_arr_end(w);
        }
        jw_obj_end(w);
    }
    jw_arr_end(w);
}
