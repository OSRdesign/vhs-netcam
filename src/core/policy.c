#include "policy.h"

#include <math.h>
#include <string.h>

// ---- frame-rate gate ------------------------------------------------------

#define RG_SLACK_US 2000   // frame timestamps jitter by a little

void rg_init(rategate_t *g, double fps)
{
    g->started = false;
    g->next_us = 0;
    rg_set_fps(g, fps);
}

void rg_set_fps(rategate_t *g, double fps)
{
    g->period_us = fps > 0 ? (int64_t)(1000000.0 / fps + 0.5) : 0;
}

bool rg_accept(rategate_t *g, int64_t t_us)
{
    if (g->period_us <= 0) {
        g->started = false;
        return true;
    }
    if (!g->started) {
        g->started = true;
        g->next_us = t_us + g->period_us;
        return true;
    }
    if (t_us + RG_SLACK_US < g->next_us) {
        return false;
    }
    if (t_us - g->next_us > g->period_us) {
        g->next_us = t_us + g->period_us;   // after a gap: no catching up
    } else {
        g->next_us += g->period_us;
    }
    return true;
}

// ---- thermal guard ----------------------------------------------------------

void th_init(thermal_t *t, float throttle_c, float pause_c, float resume_c, float hyst_c)
{
    t->throttle_c = throttle_c;
    t->pause_c = pause_c;
    t->resume_c = resume_c;
    t->hyst_c = hyst_c;
    t->state = TH_OK;
}

th_state_t th_update(thermal_t *t, float c)
{
    if (isnan(c)) {
        return t->state;
    }
    switch (t->state) {
    case TH_OK:
        if (c >= t->pause_c) {
            t->state = TH_PAUSE;
        } else if (c >= t->throttle_c) {
            t->state = TH_THROTTLE;
        }
        break;
    case TH_THROTTLE:
        if (c >= t->pause_c) {
            t->state = TH_PAUSE;
        } else if (c < t->throttle_c - t->hyst_c) {
            t->state = TH_OK;
        }
        break;
    case TH_PAUSE:
        if (c < t->resume_c) {
            t->state = c < t->throttle_c - t->hyst_c ? TH_OK : TH_THROTTLE;
        }
        break;
    }
    return t->state;
}

const char *th_name(th_state_t s)
{
    switch (s) {
    case TH_THROTTLE: return "throttled";
    case TH_PAUSE: return "paused";
    default: return "ok";
    }
}

// ---- pairing window ---------------------------------------------------------

void pw_init(pairwin_t *p, uint32_t hold_ms, uint32_t window_ms)
{
    memset(p, 0, sizeof(*p));
    p->hold_ms = hold_ms;
    p->window_ms = window_ms;
}

bool pw_button(pairwin_t *p, uint32_t now, bool pressed)
{
    if (!pressed) {
        p->pressed = false;
        p->fired = false;
        return false;
    }
    if (!p->pressed) {
        p->pressed = true;
        p->press_t = now;
        p->fired = false;
        return false;
    }
    if (!p->fired && now - p->press_t >= p->hold_ms) {
        p->fired = true;
        pw_open(p, now);
        return true;
    }
    return false;
}

void pw_open(pairwin_t *p, uint32_t now)
{
    p->open = true;
    p->open_t = now;
}

void pw_close(pairwin_t *p)
{
    p->open = false;
}

bool pw_is_open(pairwin_t *p, uint32_t now)
{
    if (p->open && now - p->open_t >= p->window_ms) {
        p->open = false;
    }
    return p->open;
}

uint32_t pw_remaining_ms(pairwin_t *p, uint32_t now)
{
    if (!pw_is_open(p, now)) {
        return 0;
    }
    return p->window_ms - (now - p->open_t);
}

bool pw_take(pairwin_t *p, uint32_t now)
{
    if (!pw_is_open(p, now)) {
        return false;
    }
    p->open = false;
    return true;
}

// ---- LED --------------------------------------------------------------------

led_pattern_t led_choose(bool pairing, bool active, bool joining, bool reachable)
{
    if (pairing) {
        return LED_PAIRING;
    }
    if (active) {
        return LED_ON;
    }
    if (joining) {
        return LED_JOINING;
    }
    return reachable ? LED_OFF : LED_SLOW;
}

bool led_level(led_pattern_t p, uint32_t t)
{
    switch (p) {
    case LED_ON: return true;
    case LED_SLOW: return (t % 2000) < 1000;             // 1 s on, 1 s off
    case LED_JOINING: return (t % 1000) < 100;            // a short blink every second
    case LED_PAIRING: return (t % 200) < 100;             // 5 Hz
    default: return false;
    }
}

const char *led_name(led_pattern_t p)
{
    switch (p) {
    case LED_ON: return "on";
    case LED_SLOW: return "slow_blink";
    case LED_JOINING: return "joining";
    case LED_PAIRING: return "pairing";
    default: return "off";
    }
}

// ---- Wi-Fi ------------------------------------------------------------------

bool wifi_should_fallback(bool mode_ap, bool ever_connected, uint32_t since_start_ms, uint32_t fallback_ms)
{
    return !mode_ap && !ever_connected && since_start_ms >= fallback_ms;
}

int wifi_pick(const char *const *stored, int n_stored, const scan_seen_t *seen, int n_seen)
{
    int best = -1;
    int best_rssi = -1000;
    for (int i = 0; i < n_stored; i++) {
        if (!stored[i] || !stored[i][0]) {
            continue;
        }
        for (int k = 0; k < n_seen; k++) {
            if (seen[k].ssid && strcmp(seen[k].ssid, stored[i]) == 0 && seen[k].rssi > best_rssi) {
                best = i;
                best_rssi = seen[k].rssi;
            }
        }
    }
    return best;
}

bool name_ok(const char *s)
{
    if (!s) {
        return false;
    }
    size_t n = strlen(s);
    if (n == 0 || n > 32) {
        return false;
    }
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned c = *p;
        int more;
        unsigned cp;
        if (c < 0x20 || c == 0x7f) {
            return false;
        }
        if (c < 0x80) {
            p++;
            continue;
        } else if ((c & 0xe0) == 0xc0) {
            more = 1;
            cp = c & 0x1f;
        } else if ((c & 0xf0) == 0xe0) {
            more = 2;
            cp = c & 0x0f;
        } else if ((c & 0xf8) == 0xf0) {
            more = 3;
            cp = c & 0x07;
        } else {
            return false;
        }
        p++;
        for (int i = 0; i < more; i++, p++) {
            if ((*p & 0xc0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (*p & 0x3f);
        }
        // Overlong forms, surrogates, beyond Unicode, C1 controls.
        if ((more == 1 && cp < 0x80) || (more == 2 && cp < 0x800) || (more == 3 && cp < 0x10000) ||
            (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff || (cp >= 0x80 && cp < 0xa0)) {
            return false;
        }
    }
    return true;
}
