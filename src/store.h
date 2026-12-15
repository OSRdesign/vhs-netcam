// Settings kept in flash (NVS), with a copy in RAM.
//
// The Wi-Fi networks are not kept in RAM: they are read into a caller's buffer
// when needed and never printed, logged or sent anywhere.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "controls.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char name[33];          // the camera's name (UTF-8)
    bool mode_ap;           // stored mode: false = "wifi" (home networks), true = "ap"
    uint32_t ap_addr;       // the own network's address, host byte order (10.44.0.1)
    char ap_pass[13];       // the own network's WPA2 passphrase (12 characters)
    char token[33];         // the pairing token (32 hex digits)
    int size;               // default picture size (F0_SIZES index)
    int quality;            // JPEG quality 4-63 (lower is better)
    int fps_cap;            // frames per second, 0 = as fast as the size allows
    int mic_rate;           // 16000 or 32000
    int video_bias_us;      // subtracted from the frames' timestamps (clap calibration)
    int ctl[CTL_COUNT];     // picture controls
    uint32_t ctl_set;       // bit per control: set by a user (else the sensor's own value)
} settings_t;

// Loads everything (defaults for missing keys). Call after nvs_flash_init.
void store_init(void);
// Creates the token and the AP passphrase when missing. Call once the radio
// runs (the hardware RNG is a true random source then).
void store_ensure_secrets(void);

// The settings in RAM. Change fields, then call store_save().
settings_t *store(void);
bool store_save(void);
// A copy of the name (the name may change while another task reads it).
void store_name(char *out, int cap);
bool store_set_name(const char *name);
void store_new_token(void);
// A copy of the token (33 bytes).
void store_token(char out[33]);

// Wi-Fi networks, WIFI_SLOTS slots. Slot 0 uses the F0 probe's keys, so a
// network typed into the probe is kept.
bool store_wifi_get(int slot, char ssid[33], char pass[65]);
bool store_wifi_set(int slot, const char *ssid, const char *pass);
void store_wifi_erase(int slot);
bool store_wifi_used(int slot);
int store_wifi_count(void);
// The first free slot, or -1.
int store_wifi_free_slot(void);

#ifdef __cplusplus
}
#endif
