#include "net.h"

#include <stdio.h>
#include <string.h>

#include "config.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "http.h"
#include "nvs.h"
#include "out.h"

static esp_netif_t *s_netif;
static esp_timer_handle_t s_retry_timer;
static volatile bool s_have;        // a network is stored
static volatile bool s_connected;
static int s_failures;
static int64_t s_connect_t0;
static char s_ip[16] = "-";
static wifi_ps_type_t s_ps = WIFI_PS_NONE;

static void emit_state(const char *state, int reason, const char *hint)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "wifi");
    rep_str(&r, "state", state);
    if (reason >= 0) {
        rep_int(&r, "reason", reason);
    }
    if (hint) {
        rep_str(&r, "hint", hint);
    }
    if (s_connected) {
        rep_str(&r, "ip", s_ip);
        rep_int(&r, "rssi", net_rssi());
        rep_int(&r, "ch", net_channel());
        rep_int(&r, "join_ms", (esp_timer_get_time() - s_connect_t0) / 1000);
        rep_str(&r, "ps", net_power_save());
    }
    out_emit(&r);
}

static const char *reason_hint(int reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "network_not_found:check_name,2.4GHz,antenna";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "check_password";
    case WIFI_REASON_ASSOC_LEAVE:
        return "left";
    default:
        return NULL;
    }
}

// Reads the stored network into cfg. False when none is stored.
static bool load_config(wifi_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    char ssid[33] = {0};
    char pass[65] = {0};
    size_t ls = sizeof(ssid);
    size_t lp = sizeof(pass);
    bool ok = nvs_get_str(h, "ssid", ssid, &ls) == ESP_OK && ssid[0] != '\0';
    if (ok && nvs_get_str(h, "pass", pass, &lp) != ESP_OK) {
        pass[0] = '\0';
    }
    nvs_close(h);
    if (ok) {
        memcpy(cfg->sta.ssid, ssid, strnlen(ssid, sizeof(cfg->sta.ssid)));
        memcpy(cfg->sta.password, pass, strnlen(pass, sizeof(cfg->sta.password)));
        cfg->sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        cfg->sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        cfg->sta.scan_method = WIFI_ALL_CHANNEL_SCAN;      // the strongest node of a mesh
        cfg->sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    }
    secure_zero(ssid, sizeof(ssid));
    secure_zero(pass, sizeof(pass));
    return ok;
}

static void connect_now(void)
{
    wifi_config_t cfg;
    s_have = load_config(&cfg);
    if (!s_have) {
        secure_zero(&cfg, sizeof(cfg));
        return;
    }
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    secure_zero(&cfg, sizeof(cfg));
    s_connect_t0 = esp_timer_get_time();
    emit_state("connecting", -1, NULL);
    esp_wifi_connect();
}

static void retry_cb(void *arg)
{
    (void)arg;
    if (s_have && !s_connected) {
        connect_now();
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        connect_now();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        bool was = s_connected;
        s_connected = false;
        strcpy(s_ip, "-");
        if (was) {
            http_on_disconnected();
        }
        emit_state("disconnected", d ? d->reason : -1, d ? reason_hint(d->reason) : NULL);
        if (s_have) {
            // 1, 2, 4, 8, then every 10 s
            int delay_s = s_failures < 4 ? (1 << s_failures) : 10;
            s_failures++;
            esp_timer_stop(s_retry_timer);
            esp_timer_start_once(s_retry_timer, (uint64_t)delay_s * 1000000);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
        s_connected = true;
        s_failures = 0;
        esp_wifi_set_ps(s_ps);
        emit_state("connected", -1, NULL);
        http_on_connected();
    }
}

void net_init(void)
{
    esp_netif_init();
    esp_event_loop_create_default();
    s_netif = esp_netif_create_default_wifi_sta();
    char host[24];
    snprintf(host, sizeof(host), "vhs-cam-f0");
    esp_netif_set_hostname(s_netif, host);

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&init);
    // The network lives in our own NVS namespace only.
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_mode(WIFI_MODE_STA);

    const esp_timer_create_args_t targs = {.callback = retry_cb, .name = "wifi_retry"};
    esp_timer_create(&targs, &s_retry_timer);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);

    wifi_config_t cfg;
    s_have = load_config(&cfg);
    secure_zero(&cfg, sizeof(cfg));
    esp_wifi_start();
    if (!s_have) {
        out_msg("No Wi-Fi network stored. Type: wifi add");
    }
}

bool net_save(const char *ssid, const char *password)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_set_str(h, "ssid", ssid) == ESP_OK && nvs_set_str(h, "pass", password) == ESP_OK &&
              nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (!ok) {
        return false;
    }
    s_have = true;
    s_failures = 0;
    esp_timer_stop(s_retry_timer);
    if (s_connected) {
        esp_wifi_disconnect();  // the disconnect event joins the new network
    } else {
        esp_wifi_disconnect();  // ends an attempt with the old network, if any
        connect_now();
    }
    return true;
}

void net_forget(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "ssid");
        nvs_erase_key(h, "pass");
        nvs_commit(h);
        nvs_close(h);
    }
    s_have = false;
    esp_timer_stop(s_retry_timer);
    esp_wifi_disconnect();
    wifi_config_t blank = {0};
    esp_wifi_set_config(WIFI_IF_STA, &blank);
}

bool net_has_network(void)
{
    return s_have;
}

bool net_connected(void)
{
    return s_connected;
}

const char *net_ip(void)
{
    return s_ip;
}

int net_rssi(void)
{
    wifi_ap_record_t ap;
    if (!s_connected || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return 0;
    }
    return ap.rssi;
}

int net_channel(void)
{
    wifi_ap_record_t ap;
    if (!s_connected || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return 0;
    }
    return ap.primary;
}

bool net_set_power_save(const char *mode)
{
    if (strcmp(mode, "none") == 0) {
        s_ps = WIFI_PS_NONE;
    } else if (strcmp(mode, "min") == 0) {
        s_ps = WIFI_PS_MIN_MODEM;
    } else {
        return false;
    }
    esp_wifi_set_ps(s_ps);
    return true;
}

const char *net_power_save(void)
{
    return s_ps == WIFI_PS_NONE ? "none" : "min";
}
