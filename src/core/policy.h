// Small decisions of the camera firmware, kept free of ESP-IDF so they are
// tested on the PC: the frame-rate gate, the thermal guard, the pairing
// window, the LED patterns, the Wi-Fi choices and the name rule.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- frame-rate gate ------------------------------------------------------
// Passes frames so the average rate stays at or under a cap, judged by the
// frames' own timestamps. A gap longer than a period does not cause a burst.
typedef struct {
    int64_t period_us;   // 0: every frame passes
    int64_t next_us;
    bool started;
} rategate_t;

void rg_init(rategate_t *g, double fps);   // fps <= 0: no cap
// Changes the cap and keeps the phase.
void rg_set_fps(rategate_t *g, double fps);
bool rg_accept(rategate_t *g, int64_t t_us);

// ---- thermal guard ----------------------------------------------------------
// OK -> THROTTLE at throttle_c (the frame-rate cap is halved), THROTTLE ->
// PAUSE at pause_c (the camera stops), PAUSE -> THROTTLE below resume_c,
// THROTTLE -> OK below throttle_c - hyst_c. A NaN reading changes nothing.
typedef enum { TH_OK = 0, TH_THROTTLE = 1, TH_PAUSE = 2 } th_state_t;

typedef struct {
    float throttle_c;
    float pause_c;
    float resume_c;
    float hyst_c;
    th_state_t state;
} thermal_t;

void th_init(thermal_t *t, float throttle_c, float pause_c, float resume_c, float hyst_c);
// Feeds one reading; returns the new state.
th_state_t th_update(thermal_t *t, float temp_c);
const char *th_name(th_state_t s);

// ---- pairing window ---------------------------------------------------------
// The BOOT button held for hold_ms opens the window for window_ms; POST /pair
// takes the token once, which closes it. Times are milliseconds from any
// wrapping 32-bit clock.
typedef struct {
    uint32_t hold_ms;
    uint32_t window_ms;
    bool pressed;
    bool fired;            // this press already opened the window
    uint32_t press_t;
    bool open;
    uint32_t open_t;
} pairwin_t;

void pw_init(pairwin_t *p, uint32_t hold_ms, uint32_t window_ms);
// Feeds the button (true = held down). Returns true when this call opened the window.
bool pw_button(pairwin_t *p, uint32_t now_ms, bool pressed);
void pw_open(pairwin_t *p, uint32_t now_ms);
void pw_close(pairwin_t *p);
bool pw_is_open(pairwin_t *p, uint32_t now_ms);
uint32_t pw_remaining_ms(pairwin_t *p, uint32_t now_ms);
// True once per open window (the token may be handed out); closes the window.
bool pw_take(pairwin_t *p, uint32_t now_ms);

// ---- LED (report 066, N12) --------------------------------------------------
typedef enum {
    LED_OFF,          // connected and idle
    LED_ON,           // a stream or a recording runs (the privacy light)
    LED_SLOW,         // no network, or set-up needed
    LED_JOINING,      // short blinks: joining a network
    LED_PAIRING,      // fast blink: the pairing window is open
} led_pattern_t;

led_pattern_t led_choose(bool pairing, bool active, bool joining, bool reachable);
// The LED's state at t_ms for a pattern.
bool led_level(led_pattern_t p, uint32_t t_ms);
const char *led_name(led_pattern_t p);

// ---- Wi-Fi ------------------------------------------------------------------
// Auto-fallback (N9): in "wifi" mode, when no stored network was joined within
// fallback_ms of the start, the camera starts its own network until the next start.
bool wifi_should_fallback(bool mode_ap, bool ever_connected, uint32_t since_start_ms, uint32_t fallback_ms);

typedef struct {
    const char *ssid;   // NUL-terminated, up to 32 bytes
    int rssi;
} scan_seen_t;

// Among the stored networks (stored[i] NULL or "" = empty slot), the one seen
// in the scan with the strongest signal. Returns its slot or -1.
int wifi_pick(const char *const *stored, int n_stored, const scan_seen_t *seen, int n_seen);

// A camera name: 1 to 32 bytes of valid UTF-8 without control characters.
bool name_ok(const char *s);

#ifdef __cplusplus
}
#endif
