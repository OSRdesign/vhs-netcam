#include "wifi.h"

#include <stdio.h>
#include <string.h>

#include "cam.h"
#include "config.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/ip4_addr.h"
#include "mdns.h"
#include "nvs.h"
#include "out.h"
#include "policy.h"
#include "store.h"
#include "sysinfo.h"

#define EV_GOT_IP BIT0
#define EV_DISCONNECTED BIT1
#define EV_KICK BIT2
#define JOIN_TIMEOUT_MS 15000
#define MAX_SEEN 24

static esp_netif_t *s_sta;
static esp_netif_t *s_ap;
static EventGroupHandle_t s_ev;
static TaskHandle_t s_task;
static volatile wifi_state_t s_state = WIFI_ST_IDLE;
static volatile bool s_fell_back;
static volatile bool s_nojoin;
static volatile int s_slot = -1;
static volatile int s_ap_clients;
static volatile int s_last_reason;
static volatile int s_streams;
static char s_ip[16] = "-";
static char s_ap_ssid[16];
static char s_host[20];
static bool s_mdns;
static int64_t s_t0;
static bool s_ever_connected;

static void emit_state(const char *state, int reason)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "wifi");
    rep_str(&r, "state", state);
    if (reason > 0) {
        rep_int(&r, "reason", reason);
    }
    if (s_state == WIFI_ST_CONNECTED) {
        rep_str(&r, "ip", s_ip);
        rep_int(&r, "slot", s_slot);
        rep_int(&r, "rssi", wifi_rssi());
        rep_int(&r, "ch", wifi_channel());
    } else if (s_state == WIFI_ST_AP) {
        rep_str(&r, "ip", s_ip);
        rep_str(&r, "ap", s_ap_ssid);
        rep_int(&r, "fallback", s_fell_back ? 1 : 0);
    }
    rep_str(&r, "host", s_host);
    si_rep_mem(&r);
    out_emit(&r);
}

// ---- mDNS --------------------------------------------------------------------

static void mdns_update(void)
{
    if (!s_mdns) {
        return;
    }
    char name[33];
    store_name(name, sizeof(name));
    mdns_instance_name_set(name);
    mdns_service_instance_name_set("_vhs-cam", "_tcp", name);
    mdns_service_txt_item_set("_vhs-cam", "_tcp", "name", name);
    mdns_service_txt_item_set("_vhs-cam", "_tcp", "mode", wifi_active_mode());
    mdns_service_txt_item_set("_vhs-cam", "_tcp", "sensor", cam_sensor_name());
}

static void mdns_start(void)
{
    if (s_mdns) {
        mdns_update();
        return;
    }
    if (mdns_init() != ESP_OK) {
        out_msg("mDNS did not start.");
        return;
    }
    s_mdns = true;
    char name[33];
    store_name(name, sizeof(name));
    mdns_hostname_set(s_host);
    mdns_instance_name_set(name);
    mdns_txt_item_t txt[] = {
        {"id", si_id()},
        {"name", name},
        {"fw", esp_app_get_description()->version},
        {"sensor", cam_sensor_name()},
        {"mode", wifi_active_mode()},
        {"proto", "1"},
    };
    mdns_service_add(name, "_vhs-cam", "_tcp", 80, txt, sizeof(txt) / sizeof(txt[0]));
}

void wifi_name_changed(void)
{
    mdns_update();
    esp_netif_set_hostname(s_sta, s_host);
}

// ---- events --------------------------------------------------------------------

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        s_last_reason = d ? d->reason : 0;
        xEventGroupSetBits(s_ev, EV_DISCONNECTED);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_ev, EV_GOT_IP);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        s_ap_clients++;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        if (s_ap_clients > 0) {
            s_ap_clients--;
        }
    }
}

// ---- the own network -------------------------------------------------------------

static void start_ap(bool fallback)
{
    settings_t *st = store();
    esp_wifi_stop();
    esp_wifi_set_mode(WIFI_MODE_AP);

    uint32_t a = st->ap_addr;
    esp_netif_ip_info_t ip = {0};
    ip.ip.addr = htonl(a);
    ip.gw.addr = htonl(a);
    ip.netmask.addr = htonl(0xffffff00u);
    esp_netif_dhcps_stop(s_ap);
    esp_netif_set_ip_info(s_ap, &ip);
    esp_netif_dhcps_start(s_ap);
    snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ip.ip));

    wifi_config_t cfg = {0};
    size_t n = strlen(s_ap_ssid);
    memcpy(cfg.ap.ssid, s_ap_ssid, n);
    cfg.ap.ssid_len = (uint8_t)n;
    memcpy(cfg.ap.password, st->ap_pass, strlen(st->ap_pass));
    cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.ap.channel = 6;
    cfg.ap.max_connection = AP_MAX_CLIENTS;
    cfg.ap.pmf_cfg.capable = true;
    esp_wifi_set_config(WIFI_IF_AP, &cfg);
    secure_zero(&cfg, sizeof(cfg));
    esp_wifi_start();
    s_fell_back = fallback;
    s_state = WIFI_ST_AP;
    s_slot = -1;
    mdns_start();
    mdns_update();
    emit_state(fallback ? "ap_fallback" : "ap", 0);
}

// ---- joining a home network ------------------------------------------------------

// Scans and picks the strongest stored network that is seen. With none seen,
// tries the stored ones in turn (a hidden network is not seen by a scan).
static int pick_slot(int *rotate)
{
    char ssids[WIFI_SLOTS][33];
    const char *stored[WIFI_SLOTS];
    int n_stored = 0;
    for (int i = 0; i < WIFI_SLOTS; i++) {
        char pass[65];
        stored[i] = store_wifi_get(i, ssids[i], pass) ? ssids[i] : NULL;
        n_stored += stored[i] != NULL;
        secure_zero(pass, sizeof(pass));
    }
    int pick = -1;
    if (n_stored > 0) {
        wifi_scan_config_t sc = {.show_hidden = false};
        if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
            uint16_t num = MAX_SEEN;
            static wifi_ap_record_t recs[MAX_SEEN];
            if (esp_wifi_scan_get_ap_records(&num, recs) == ESP_OK) {
                scan_seen_t seen[MAX_SEEN];
                for (int i = 0; i < num; i++) {
                    seen[i].ssid = (const char *)recs[i].ssid;
                    seen[i].rssi = recs[i].rssi;
                }
                pick = wifi_pick(stored, WIFI_SLOTS, seen, num);
                memset(recs, 0, sizeof(recs));
            }
        }
        if (pick < 0) {
            for (int k = 0; k < WIFI_SLOTS; k++) {
                int i = (*rotate + k) % WIFI_SLOTS;
                if (stored[i]) {
                    pick = i;
                    *rotate = i + 1;
                    break;
                }
            }
        }
    }
    secure_zero(ssids, sizeof(ssids));
    return pick;
}

static bool connect_slot(int slot)
{
    char ssid[33], pass[65];
    if (!store_wifi_get(slot, ssid, pass)) {
        return false;
    }
    wifi_config_t cfg = {0};
    memcpy(cfg.sta.ssid, ssid, strnlen(ssid, sizeof(cfg.sta.ssid)));
    memcpy(cfg.sta.password, pass, strnlen(pass, sizeof(cfg.sta.password)));
    cfg.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;     // the strongest node of a mesh
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    secure_zero(ssid, sizeof(ssid));
    secure_zero(pass, sizeof(pass));
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    secure_zero(&cfg, sizeof(cfg));
    xEventGroupClearBits(s_ev, EV_GOT_IP | EV_DISCONNECTED);
    return esp_wifi_connect() == ESP_OK;
}

static uint32_t since_start_ms(void)
{
    return (uint32_t)((esp_timer_get_time() - s_t0) / 1000);
}

static void wifi_task(void *arg)
{
    (void)arg;
    int failures = 0;
    int rotate = 0;
    settings_t *st = store();
    if (st->mode_ap) {
        start_ap(false);
    } else if (store_wifi_count() == 0) {
        out_msg("No Wi-Fi network stored: the camera's own network starts. Type wifi add to store one.");
        start_ap(true);
    } else {
        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_start();
        mdns_start();
    }
    for (;;) {
        if (s_state == WIFI_ST_AP) {
            // The own network runs until the next start.
            xEventGroupWaitBits(s_ev, EV_KICK, pdTRUE, pdFALSE, portMAX_DELAY);
            continue;
        }
        if (s_state == WIFI_ST_CONNECTED) {
            EventBits_t b = xEventGroupWaitBits(s_ev, EV_DISCONNECTED | EV_KICK, pdTRUE, pdFALSE, portMAX_DELAY);
            if (b & EV_KICK) {
                esp_wifi_disconnect();
                xEventGroupWaitBits(s_ev, EV_DISCONNECTED, pdTRUE, pdFALSE, pdMS_TO_TICKS(2000));
            }
            s_state = WIFI_ST_JOINING;
            s_slot = -1;
            snprintf(s_ip, sizeof(s_ip), "-");
            emit_state("disconnected", s_last_reason);
            continue;
        }
        // Joining.
        s_state = WIFI_ST_JOINING;
        if (wifi_should_fallback(false, s_ever_connected, since_start_ms(), DEF_FALLBACK_S * 1000)) {
            start_ap(true);
            continue;
        }
        if (s_nojoin) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        int slot = pick_slot(&rotate);
        if (slot < 0) {
            if (store_wifi_count() == 0 && !s_ever_connected) {
                start_ap(true);
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        emit_state("joining", 0);
        bool ok = connect_slot(slot);
        EventBits_t b = ok ? xEventGroupWaitBits(s_ev, EV_GOT_IP | EV_DISCONNECTED | EV_KICK, pdTRUE, pdFALSE,
                                                 pdMS_TO_TICKS(JOIN_TIMEOUT_MS))
                           : 0;
        if (b & EV_GOT_IP) {
            s_state = WIFI_ST_CONNECTED;
            s_slot = slot;
            s_ever_connected = true;
            failures = 0;
            esp_wifi_set_ps(s_streams > 0 ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
            emit_state("connected", 0);
            mdns_update();
            continue;
        }
        esp_wifi_disconnect();
        if (!(b & EV_DISCONNECTED)) {
            xEventGroupWaitBits(s_ev, EV_DISCONNECTED, pdTRUE, pdFALSE, pdMS_TO_TICKS(1000));
        }
        emit_state("join_failed", s_last_reason);
        // 1, 2, 4, 8, then every 10 s
        int delay_s = failures < 4 ? (1 << failures) : 10;
        failures++;
        xEventGroupWaitBits(s_ev, EV_KICK, pdTRUE, pdFALSE, pdMS_TO_TICKS(delay_s * 1000));
    }
}

// The test hook survives one restart: set by "test nojoin", read and erased here.
static bool take_nojoin_flag(void)
{
    nvs_handle_t h;
    int32_t v = 0;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    if (nvs_get_i32(h, "tnojoin", &v) == ESP_OK) {
        nvs_erase_key(h, "tnojoin");
        nvs_commit(h);
    }
    nvs_close(h);
    return v == 1;
}

void wifi_init(void)
{
    s_t0 = esp_timer_get_time();
    if (take_nojoin_flag()) {
        s_nojoin = true;
        out_msg("Test: no network is joined at this start (the own network follows after %d s).", DEF_FALLBACK_S);
    }
    s_ev = xEventGroupCreate();
    esp_netif_init();
    esp_event_loop_create_default();
    s_sta = esp_netif_create_default_wifi_sta();
    s_ap = esp_netif_create_default_wifi_ap();
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_host, sizeof(s_host), "vhs-cam-%02x%02x", mac[4], mac[5]);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "VHS-CAM-%02X%02X", mac[4], mac[5]);
    esp_netif_set_hostname(s_sta, s_host);

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&init);
    // Networks live in our own NVS namespace only.
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    xTaskCreatePinnedToCore(wifi_task, "wifi", 4096, NULL, 4, &s_task, 0);
}

wifi_state_t wifi_state(void)
{
    return s_state;
}

const char *wifi_state_name(void)
{
    switch (s_state) {
    case WIFI_ST_JOINING: return "joining";
    case WIFI_ST_CONNECTED: return "connected";
    case WIFI_ST_AP: return "ap";
    default: return "idle";
    }
}

bool wifi_reachable(void)
{
    return s_state == WIFI_ST_CONNECTED || s_state == WIFI_ST_AP;
}

bool wifi_joining(void)
{
    return s_state == WIFI_ST_JOINING || s_state == WIFI_ST_IDLE;
}

const char *wifi_active_mode(void)
{
    return s_state == WIFI_ST_AP ? "ap" : "wifi";
}

bool wifi_fell_back(void)
{
    return s_fell_back;
}

const char *wifi_ip(void)
{
    return s_ip;
}

int wifi_rssi(void)
{
    wifi_ap_record_t ap;
    if (s_state != WIFI_ST_CONNECTED || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return 0;
    }
    return ap.rssi;
}

int wifi_channel(void)
{
    wifi_ap_record_t ap;
    if (s_state != WIFI_ST_CONNECTED || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return s_state == WIFI_ST_AP ? 6 : 0;
    }
    return ap.primary;
}

int wifi_ap_clients(void)
{
    return s_ap_clients;
}

const char *wifi_ap_ssid(void)
{
    return s_ap_ssid;
}

const char *wifi_hostname(void)
{
    return s_host;
}

int wifi_joined_slot(void)
{
    return s_slot;
}

void wifi_stream_active(bool on)
{
    s_streams += on ? 1 : -1;
    if (s_streams < 0) {
        s_streams = 0;
    }
    if (s_state == WIFI_ST_CONNECTED) {
        esp_wifi_set_ps(s_streams > 0 ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
    }
}

const char *wifi_power_save(void)
{
    wifi_ps_type_t ps = WIFI_PS_NONE;
    esp_wifi_get_ps(&ps);
    return ps == WIFI_PS_NONE ? "none" : "min";
}

void wifi_networks_changed(void)
{
    if (s_state != WIFI_ST_AP) {
        xEventGroupSetBits(s_ev, EV_KICK);
    }
}

bool wifi_test_nojoin(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_set_i32(h, "tnojoin", 1) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

void wifi_scan_report(void)
{
    if (s_state == WIFI_ST_AP) {
        out_msg("The camera's own network runs: no scan (it would drop its clients).");
        return;
    }
    if (s_state == WIFI_ST_JOINING) {
        out_msg("Joining: try again in a few seconds.");
        return;
    }
    wifi_scan_config_t sc = {.show_hidden = false};
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) {
        out_msg("The scan did not run.");
        return;
    }
    uint16_t num = MAX_SEEN;
    static wifi_ap_record_t recs[MAX_SEEN];
    if (esp_wifi_scan_get_ap_records(&num, recs) != ESP_OK) {
        num = 0;
    }
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "scan");
    rep_int(&r, "networks", num);
    for (int slot = 0; slot < WIFI_SLOTS; slot++) {
        char ssid[33], pass[65];
        char key[8];
        snprintf(key, sizeof(key), "slot%d", slot);
        if (!store_wifi_get(slot, ssid, pass)) {
            rep_str(&r, key, "empty");
            continue;
        }
        int best = 0;
        for (int i = 0; i < num; i++) {
            if (strcmp((const char *)recs[i].ssid, ssid) == 0 && (best == 0 || recs[i].rssi > best)) {
                best = recs[i].rssi;
            }
        }
        secure_zero(ssid, sizeof(ssid));
        secure_zero(pass, sizeof(pass));
        if (best) {
            rep_int(&r, key, best);
        } else {
            rep_str(&r, key, "not_seen");
        }
    }
    memset(recs, 0, sizeof(recs));
    out_emit(&r);
}
