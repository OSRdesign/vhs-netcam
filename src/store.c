#include "store.h"

#include <stdio.h>
#include <string.h>

#include "args.h"
#include "config.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "netrules.h"
#include "nvs.h"
#include "out.h"
#include "policy.h"
#include "sysinfo.h"

static settings_t s_set;
static SemaphoreHandle_t s_lock;

static const char *const k_ssid_key[WIFI_SLOTS] = {"ssid", "ssid1", "ssid2"};
static const char *const k_pass_key[WIFI_SLOTS] = {"pass", "pass1", "pass2"};

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

static int32_t get_i32(nvs_handle_t h, const char *key, int32_t def)
{
    int32_t v;
    return nvs_get_i32(h, key, &v) == ESP_OK ? v : def;
}

static void get_str(nvs_handle_t h, const char *key, char *out, size_t cap, const char *def)
{
    size_t len = cap;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) {
        snprintf(out, cap, "%s", def);
    }
}

void store_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    settings_t *s = &s_set;
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "VHS camera %s", si_short_id());
    ipv4_parse(DEF_AP_ADDR, &s->ap_addr);
    s->size = f0_size_find(DEF_SIZE);
    s->quality = DEF_QUALITY;
    s->fps_cap = DEF_FPS_CAP;
    s->mic_rate = DEF_MIC_RATE;
    for (int i = 0; i < CTL_COUNT; i++) {
        s->ctl[i] = ctl_desc(SENSOR_OV3660, (ctl_id_t)i).def;
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;   // nothing stored yet
    }
    char tmp[40];
    get_str(h, "name", tmp, sizeof(tmp), "");
    if (name_ok(tmp)) {
        snprintf(s->name, sizeof(s->name), "%s", tmp);
    }
    s->mode_ap = get_i32(h, "mode", 0) == 1;
    uint32_t a = (uint32_t)get_i32(h, "apaddr", 0);
    if (ap_address_ok(a)) {
        s->ap_addr = a;
    }
    get_str(h, "appass", s->ap_pass, sizeof(s->ap_pass), "");
    get_str(h, "token", s->token, sizeof(s->token), "");
    if (!token_format_ok(s->token)) {
        s->token[0] = '\0';
    }
    int v = get_i32(h, "size", s->size);
    if (v >= 0 && v < F0_SIZE_COUNT) {
        s->size = v;
    }
    v = get_i32(h, "quality", s->quality);
    if (v >= 4 && v <= 63) {
        s->quality = v;
    }
    v = get_i32(h, "fpscap", s->fps_cap);
    if (v >= 0 && v <= 30) {
        s->fps_cap = v;
    }
    v = get_i32(h, "micrate", s->mic_rate);
    if (v == 16000 || v == 32000) {
        s->mic_rate = v;
    }
    v = get_i32(h, "vbias", 0);
    if (v >= -200000 && v <= 200000) {
        s->video_bias_us = v;
    }
    int16_t ctl[CTL_COUNT];
    size_t len = sizeof(ctl);
    if (nvs_get_blob(h, "ctl", ctl, &len) == ESP_OK && len == sizeof(ctl)) {
        s->ctl_set = (uint32_t)get_i32(h, "ctlset", 0);
        for (int i = 0; i < CTL_COUNT; i++) {
            if (s->ctl_set & (1u << i)) {
                s->ctl[i] = ctl[i];
            }
        }
    }
    nvs_close(h);
}

settings_t *store(void)
{
    return &s_set;
}

bool store_save(void)
{
    lock();
    nvs_handle_t h;
    bool ok = nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK;
    if (ok) {
        settings_t *s = &s_set;
        int16_t ctl[CTL_COUNT];
        for (int i = 0; i < CTL_COUNT; i++) {
            ctl[i] = (int16_t)s->ctl[i];
        }
        ok = nvs_set_str(h, "name", s->name) == ESP_OK && nvs_set_i32(h, "mode", s->mode_ap ? 1 : 0) == ESP_OK &&
             nvs_set_i32(h, "apaddr", (int32_t)s->ap_addr) == ESP_OK && nvs_set_str(h, "appass", s->ap_pass) == ESP_OK &&
             nvs_set_str(h, "token", s->token) == ESP_OK && nvs_set_i32(h, "size", s->size) == ESP_OK &&
             nvs_set_i32(h, "quality", s->quality) == ESP_OK && nvs_set_i32(h, "fpscap", s->fps_cap) == ESP_OK &&
             nvs_set_i32(h, "micrate", s->mic_rate) == ESP_OK && nvs_set_i32(h, "vbias", s->video_bias_us) == ESP_OK &&
             nvs_set_blob(h, "ctl", ctl, sizeof(ctl)) == ESP_OK &&
             nvs_set_i32(h, "ctlset", (int32_t)s->ctl_set) == ESP_OK && nvs_commit(h) == ESP_OK;
        nvs_close(h);
    }
    unlock();
    return ok;
}

void store_name(char *out, int cap)
{
    lock();
    snprintf(out, (size_t)cap, "%s", s_set.name);
    unlock();
}

bool store_set_name(const char *name)
{
    if (!name_ok(name)) {
        return false;
    }
    lock();
    snprintf(s_set.name, sizeof(s_set.name), "%s", name);
    unlock();
    return store_save();
}

static void random_token(char out[33])
{
    uint8_t raw[16];
    esp_fill_random(raw, sizeof(raw));
    hex_encode(raw, sizeof(raw), out);
    secure_zero(raw, sizeof(raw));
}

void store_token(char out[33])
{
    lock();
    memcpy(out, s_set.token, 33);
    unlock();
}

void store_new_token(void)
{
    lock();
    random_token(s_set.token);
    unlock();
    store_save();
}

void store_ensure_secrets(void)
{
    bool changed = false;
    lock();
    if (!token_format_ok(s_set.token)) {
        random_token(s_set.token);
        changed = true;
    }
    if (strlen(s_set.ap_pass) != 12) {
        // No 0/o, 1/l/i: the passphrase is typed by hand on the deck.
        static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
        const uint32_t n = sizeof(alphabet) - 1;
        for (int i = 0; i < 12;) {
            uint32_t r = esp_random();
            if (r >= UINT32_MAX - (UINT32_MAX % n)) {
                continue;   // no modulo bias
            }
            s_set.ap_pass[i++] = alphabet[r % n];
        }
        s_set.ap_pass[12] = '\0';
        changed = true;
    }
    unlock();
    if (changed) {
        store_save();
    }
}

// ---- Wi-Fi networks ----------------------------------------------------------

bool store_wifi_get(int slot, char ssid[33], char pass[65])
{
    ssid[0] = '\0';
    pass[0] = '\0';
    if (slot < 0 || slot >= WIFI_SLOTS) {
        return false;
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t ls = 33, lp = 65;
    bool ok = nvs_get_str(h, k_ssid_key[slot], ssid, &ls) == ESP_OK && ssid[0] != '\0';
    if (ok && nvs_get_str(h, k_pass_key[slot], pass, &lp) != ESP_OK) {
        pass[0] = '\0';
    }
    nvs_close(h);
    if (!ok) {
        ssid[0] = '\0';
        pass[0] = '\0';
    }
    return ok;
}

bool store_wifi_set(int slot, const char *ssid, const char *pass)
{
    if (slot < 0 || slot >= WIFI_SLOTS) {
        return false;
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_set_str(h, k_ssid_key[slot], ssid) == ESP_OK && nvs_set_str(h, k_pass_key[slot], pass) == ESP_OK &&
              nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

void store_wifi_erase(int slot)
{
    if (slot < 0 || slot >= WIFI_SLOTS) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, k_ssid_key[slot]);
        nvs_erase_key(h, k_pass_key[slot]);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool store_wifi_used(int slot)
{
    char ssid[33], pass[65];
    bool used = store_wifi_get(slot, ssid, pass);
    secure_zero(ssid, sizeof(ssid));
    secure_zero(pass, sizeof(pass));
    return used;
}

int store_wifi_count(void)
{
    int n = 0;
    for (int i = 0; i < WIFI_SLOTS; i++) {
        n += store_wifi_used(i);
    }
    return n;
}

int store_wifi_free_slot(void)
{
    for (int i = 0; i < WIFI_SLOTS; i++) {
        if (!store_wifi_used(i)) {
            return i;
        }
    }
    return -1;
}
