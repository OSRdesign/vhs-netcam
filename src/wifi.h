// Wi-Fi: the home networks (up to WIFI_SLOTS, the strongest one seen is
// joined) or the camera's own network (SoftAP), never both at once (N9).
// In "wifi" mode the camera starts its own network when no stored network was
// joined within DEF_FALLBACK_S of the start, until the next start. mDNS
// announces _vhs-cam._tcp in both modes.
//
// The networks' names and passwords are never printed, logged or sent.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void wifi_init(void);

typedef enum {
    WIFI_ST_IDLE,       // no network stored and not started yet
    WIFI_ST_JOINING,    // looking for / joining a stored network
    WIFI_ST_CONNECTED,  // on a home network
    WIFI_ST_AP,         // the camera's own network runs
} wifi_state_t;

wifi_state_t wifi_state(void);
const char *wifi_state_name(void);
// True when clients can reach the camera (joined, or the own network runs).
bool wifi_reachable(void);
bool wifi_joining(void);
// "wifi" or "ap": what runs now (may differ from the stored mode after a fallback).
const char *wifi_active_mode(void);
bool wifi_fell_back(void);
const char *wifi_ip(void);
int wifi_rssi(void);              // 0 when not on a home network
int wifi_channel(void);
int wifi_ap_clients(void);
// The own network's name, VHS-CAM-XXXX.
const char *wifi_ap_ssid(void);
// The mDNS host name, vhs-cam-xxxx (".local" is added by resolvers).
const char *wifi_hostname(void);
int wifi_joined_slot(void);       // -1 when not joined

// Power save off while a stream runs (the radio answers at once), on otherwise.
void wifi_stream_active(bool on);
const char *wifi_power_save(void);

// A stored network changed: join again (the strongest stored one).
void wifi_networks_changed(void);
// The name changed: mDNS follows.
void wifi_name_changed(void);

// Test hook: at the next start only, join no network (the fallback to the
// own network then shows after DEF_FALLBACK_S).
bool wifi_test_nojoin(void);

// Scan summary for the console: how many networks are near, and for each
// stored slot whether it is seen and how strong. Prints no names.
void wifi_scan_report(void);

#ifdef __cplusplus
}
#endif
