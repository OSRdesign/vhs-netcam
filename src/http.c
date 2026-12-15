#include "http.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "args.h"
#include "av.h"
#include "cam.h"
#include "config.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "health.h"
#include "jsonr.h"
#include "jsonw.h"
#include "led.h"
#include "lwip/sockets.h"
#include "mic.h"
#include "netrules.h"
#include "out.h"
#include "pair.h"
#include "rec.h"
#include "sd.h"
#include "store.h"
#include "sysinfo.h"
#include "wifi.h"

#define JSON_CAP 8192
#define BODY_MAX 1024

static httpd_handle_t s_server;
static int64_t s_last_auth_fail = -10000000;
static volatile bool s_get_busy;
static volatile bool s_stop_get;

// ---- answers -------------------------------------------------------------------

static void send_json_text(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, json);
}

static void send_error(httpd_req_t *req, const char *status, const char *code, const char *message)
{
    char buf[320];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));
    jw_obj(&w, NULL);
    jw_str(&w, "error", code);
    jw_str(&w, "message", message);
    jw_obj_end(&w);
    const char *j = jw_done(&w);
    send_json_text(req, status, j ? j : "{\"error\":\"internal\"}");
}

static const char *status_text(int code)
{
    switch (code) {
    case 400: return "400 Bad Request";
    case 401: return "401 Unauthorized";
    case 403: return "403 Forbidden";
    case 404: return "404 Not Found";
    case 409: return "409 Conflict";
    case 413: return "413 Content Too Large";
    case 416: return "416 Range Not Satisfiable";
    case 429: return "429 Too Many Requests";
    case 503: return "503 Service Unavailable";
    case 507: return "507 Insufficient Storage";
    default: return "500 Internal Server Error";
    }
}

// A JSON writer on a PSRAM buffer; send_json_w sends and frees it.
static char *json_buf(jw_t *w)
{
    char *buf = heap_caps_malloc(JSON_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf) {
        jw_init(w, buf, JSON_CAP);
    }
    return buf;
}

static void send_json_w(httpd_req_t *req, jw_t *w, char *buf)
{
    const char *j = jw_done(w);
    if (j) {
        send_json_text(req, "200 OK", j);
    } else {
        send_error(req, "500 Internal Server Error", "too_long", "The answer did not fit.");
    }
    heap_caps_free(buf);
}

// ---- access ----------------------------------------------------------------------

static bool peer_is_private(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    if (getpeername(fd, (struct sockaddr *)&ss, &len) != 0) {
        return false;
    }
    if (ss.ss_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)&ss;
        return ipv4_is_private(ntohl(in->sin_addr.s_addr));
    }
#if CONFIG_LWIP_IPV6
    if (ss.ss_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)&ss;
        const uint32_t *w = in6->sin6_addr.un.u32_addr;
        if (w[0] == 0 && w[1] == 0 && w[2] == htonl(0xffff)) {   // IPv4 mapped
            return ipv4_is_private(ntohl(w[3]));
        }
        const uint8_t *b = in6->sin6_addr.un.u8_addr;
        return (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) || (b[0] & 0xfe) == 0xfc;   // link-local, ULA
    }
#endif
    return false;
}

static void get_query(httpd_req_t *req, char *query, size_t cap)
{
    query[0] = '\0';
    if (httpd_req_get_url_query_len(req) + 1 > cap || httpd_req_get_url_query_str(req, query, cap) != ESP_OK) {
        query[0] = '\0';
    }
}

// True when the request may go on; otherwise the answer has been sent.
static bool allowed(httpd_req_t *req, const char *query)
{
    if (!peer_is_private(req)) {
        send_error(req, "403 Forbidden", "lan_only", "Only clients on the local network are served.");
        return false;
    }
    char given[48] = "";
    if (httpd_query_key_value(query, "t", given, sizeof(given)) != ESP_OK) {
        char hdr[64] = "";
        if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
            strncmp(hdr, "Bearer ", 7) == 0) {
            snprintf(given, sizeof(given), "%s", hdr + 7);
        }
        secure_zero(hdr, sizeof(hdr));
    }
    char token[33];
    store_token(token);
    bool ok = token[0] && token_equal(given, token);
    secure_zero(token, sizeof(token));
    secure_zero(given, sizeof(given));
    if (ok) {
        return true;
    }
    int64_t now = esp_timer_get_time();
    if (now - s_last_auth_fail < 1000000) {
        send_error(req, "429 Too Many Requests", "slow_down", "One failed attempt a second.");
    } else {
        send_error(req, "401 Unauthorized", "token_needed",
                   "A token is needed: pair with the BOOT button, or read it from the USB console.");
    }
    s_last_auth_fail = now;
    return false;
}

// A POST body and its parsed pairs, on the heap: the server task's stack is small.
typedef struct {
    char body[BODY_MAX];
    jr_pair_t pairs[CTL_COUNT];
} post_t;

static post_t *post_alloc(httpd_req_t *req)
{
    post_t *p = heap_caps_malloc(sizeof(post_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        send_error(req, "503 Service Unavailable", "no_memory", "No memory.");
    }
    return p;
}

static bool read_body(httpd_req_t *req, char *buf, size_t cap, size_t *len)
{
    if (req->content_len >= cap) {
        send_error(req, "413 Content Too Large", "too_large", "The body is too long.");
        return false;
    }
    size_t got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            send_error(req, "400 Bad Request", "body", "The body could not be read.");
            return false;
        }
        got += (size_t)n;
    }
    buf[got] = '\0';
    *len = got;
    return true;
}

// Reads ?size=, ?q=, ?fps= into the given fields (size/q -1 when absent).
static bool parse_pic(httpd_req_t *req, const char *query, int *size, int *q, int *fps)
{
    char v[16];
    long n;
    *size = -1;
    *q = -1;
    if (fps) {
        *fps = 0;
    }
    if (httpd_query_key_value(query, "size", v, sizeof(v)) == ESP_OK) {
        *size = f0_size_find(v);
        if (*size < 0) {
            send_error(req, "400 Bad Request", "size", "size: QVGA VGA SVGA XGA HD SXGA UXGA FHD QXGA or WxH.");
            return false;
        }
    }
    if (httpd_query_key_value(query, "q", v, sizeof(v)) == ESP_OK) {
        if (!args_int(v, 4, 63, &n)) {
            send_error(req, "400 Bad Request", "q", "q: JPEG quality from 4 to 63 (lower is better).");
            return false;
        }
        *q = (int)n;
    }
    if (fps && httpd_query_key_value(query, "fps", v, sizeof(v)) == ESP_OK) {
        if (!args_int(v, 0, 30, &n)) {
            send_error(req, "400 Bad Request", "fps", "fps: 0 to 30 (0: the camera's cap).");
            return false;
        }
        *fps = (int)n;
    }
    return true;
}

static int query_flag(const char *query, const char *key, int def)
{
    char v[8];
    if (httpd_query_key_value(query, key, v, sizeof(v)) != ESP_OK) {
        return def;
    }
    return strcmp(v, "0") != 0 && strcmp(v, "false") != 0 && strcmp(v, "no") != 0;
}

// ---- / -----------------------------------------------------------------------------

static esp_err_t root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req,
                       "vhs-netcam: a network camera for VHS.\n"
                       "Every endpoint needs the token (Authorization: Bearer TOKEN, or ?t=TOKEN):\n"
                       "  GET /info  /status  /controls  /snapshot.jpg  /stream  /av  /sd/list  /sd/get?f=NAME\n"
                       "  POST /controls  /settings  /rec/start  /rec/stop  /sd/del?f=NAME  /reboot\n"
                       "POST /pair answers the token once, for 60 s after BOOT is held for 3 s.\n");
    return ESP_OK;
}

// ---- /info --------------------------------------------------------------------------

static esp_err_t info_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    jw_t w;
    char *buf = json_buf(&w);
    if (!buf) {
        send_error(req, "503 Service Unavailable", "no_memory", "No memory.");
        return ESP_OK;
    }
    char name[33];
    store_name(name, sizeof(name));
    settings_t *st = store();
    jw_obj(&w, NULL);
    jw_str(&w, "id", si_id());
    jw_str(&w, "name", name);
    jw_str(&w, "fw", esp_app_get_description()->version);
    jw_int(&w, "proto", 1);
    jw_str(&w, "boot_id", si_boot_id());
    jw_str(&w, "sensor", cam_sensor_name());
    jw_int(&w, "xclk_mhz", CAM_XCLK_MHZ);
    jw_arr(&w, "sizes");
    for (int i = 0; i <= cam_max_size() && i < F0_SIZE_COUNT; i++) {
        jw_obj(&w, NULL);
        jw_str(&w, "name", F0_SIZES[i].name);
        jw_int(&w, "w", F0_SIZES[i].w);
        jw_int(&w, "h", F0_SIZES[i].h);
        double f = cam_size_max_fps(i);
        if (f > 0) {
            jw_num(&w, "fps_max", f, 1);
        } else {
            jw_null(&w, "fps_max");
        }
        jw_obj_end(&w);
    }
    jw_arr_end(&w);
    jw_obj(&w, "defaults");
    jw_str(&w, "size", F0_SIZES[st->size].name);
    jw_int(&w, "quality", st->quality);
    jw_int(&w, "fps_cap", st->fps_cap);
    jw_int(&w, "video_bias_us", st->video_bias_us);
    jw_obj_end(&w);
    jw_obj(&w, "audio");
    jw_bool(&w, "present", mic_ok());
    jw_int(&w, "rate", mic_rate());
    jw_int(&w, "channels", 1);
    jw_str(&w, "format", "S16LE");
    jw_arr(&w, "rates");
    jw_int(&w, NULL, 16000);
    jw_int(&w, NULL, 32000);
    jw_arr_end(&w);
    jw_obj_end(&w);
    jw_str(&w, "mode", st->mode_ap ? "ap" : "wifi");
    jw_str(&w, "active_mode", wifi_active_mode());
    jw_bool(&w, "fallback", wifi_fell_back());
    jw_str(&w, "ip", wifi_ip());
    jw_str(&w, "host", wifi_hostname());
    if (strcmp(wifi_active_mode(), "ap") == 0) {
        jw_str(&w, "ap_ssid", wifi_ap_ssid());
    }
    jw_int(&w, "rssi", wifi_rssi());
    jw_int(&w, "uptime", esp_timer_get_time() / 1000000);
    jw_num(&w, "temp", si_temp_c(), 1);
    jw_arr(&w, "features");
    jw_str(&w, NULL, "av");
    jw_str(&w, NULL, "stream");
    jw_str(&w, NULL, "snapshot");
    jw_str(&w, NULL, "sd");
    jw_arr_end(&w);
    jw_obj_end(&w);
    send_json_w(req, &w, buf);
    return ESP_OK;
}

// ---- /status ------------------------------------------------------------------------

static esp_err_t status_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    jw_t w;
    char *buf = json_buf(&w);
    if (!buf) {
        send_error(req, "503 Service Unavailable", "no_memory", "No memory.");
        return ESP_OK;
    }
    jw_obj(&w, NULL);
    jw_int(&w, "uptime", esp_timer_get_time() / 1000000);
    jw_str(&w, "boot_id", si_boot_id());
    jw_str(&w, "reset", si_reset_reason());
    jw_num(&w, "temp", si_temp_c(), 1);
    jw_num(&w, "temp_max", health_temp_max(), 1);
    jw_str(&w, "thermal", th_name(health_thermal()));
    jw_obj(&w, "thermal_limits");
    jw_num(&w, "throttle", TH_THROTTLE_C, 0);
    jw_num(&w, "pause", TH_PAUSE_C, 0);
    jw_num(&w, "resume", TH_RESUME_C, 0);
    jw_obj_end(&w);

    jw_obj(&w, "wifi");
    jw_str(&w, "state", wifi_state_name());
    jw_str(&w, "mode", store()->mode_ap ? "ap" : "wifi");
    jw_str(&w, "active_mode", wifi_active_mode());
    jw_bool(&w, "fallback", wifi_fell_back());
    jw_str(&w, "ip", wifi_ip());
    jw_int(&w, "rssi", wifi_rssi());
    jw_int(&w, "channel", wifi_channel());
    jw_str(&w, "power_save", wifi_power_save());
    jw_int(&w, "ap_clients", wifi_ap_clients());
    jw_int(&w, "networks_stored", store_wifi_count());
    jw_obj_end(&w);

    cam_status_t cs;
    cam_status(&cs);
    char users[32];
    jw_obj(&w, "camera");
    jw_str(&w, "state", cam_state_name(cs.state));
    jw_str(&w, "sensor", cs.sensor);
    jw_str(&w, "size", F0_SIZES[cs.size].name);
    jw_int(&w, "quality", cs.quality);
    jw_num(&w, "fps", cs.fps, 2);
    jw_num(&w, "kb_avg", cs.kb_avg, 1);
    jw_int(&w, "fps_cap", cs.fps_cap);
    jw_num(&w, "fps_cap_now", cs.fps_cap_eff, 1);
    jw_str(&w, "users", cam_users_text(cs.users, users, sizeof(users)));
    jw_int(&w, "frames", cs.frames);
    jw_int(&w, "dropped", cs.dropped);
    jw_int(&w, "bad", cs.bad);
    jw_int(&w, "timeouts", cs.timeouts);
    jw_int(&w, "restarts", cs.restarts);
    jw_obj_end(&w);

    mic_status_t ms;
    mic_status(&ms);
    jw_obj(&w, "audio");
    jw_bool(&w, "present", mic_ok());
    jw_bool(&w, "running", ms.running);
    jw_int(&w, "rate", ms.rate);
    jw_int(&w, "overflows", ms.overflows);
    jw_int(&w, "lost_samples", (long long)ms.lost_samples);
    jw_num(&w, "dbfs", ms.rms_dbfs, 1);
    jw_obj_end(&w);

    av_status_json(&w);
    rec_status_json(&w);
    jw_obj(&w, "sd");
    jw_bool(&w, "mounted", sd_mounted());
    jw_obj_end(&w);

    const uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    jw_obj(&w, "memory");
    jw_int(&w, "heap_int", (long long)heap_caps_get_free_size(internal));
    jw_int(&w, "heap_int_min", (long long)heap_caps_get_minimum_free_size(internal));
    jw_int(&w, "heap_int_big", (long long)heap_caps_get_largest_free_block(internal));
    jw_int(&w, "psram", (long long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    jw_int(&w, "psram_min", (long long)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    size_t low = av_heap_low();
    if (low != SIZE_MAX) {
        jw_int(&w, "stream_heap_int_low", (long long)low);
    }
    jw_obj_end(&w);

    jw_obj(&w, "pairing");
    jw_bool(&w, "open", pair_window_open());
    jw_int(&w, "remaining_s", pair_remaining_ms() / 1000);
    jw_obj_end(&w);
    jw_str(&w, "led", led_name(led_pattern()));
    jw_obj_end(&w);
    send_json_w(req, &w, buf);
    return ESP_OK;
}

// ---- /controls ----------------------------------------------------------------------

static void controls_answer(httpd_req_t *req)
{
    jw_t w;
    char *buf = json_buf(&w);
    if (!buf) {
        send_error(req, "503 Service Unavailable", "no_memory", "No memory.");
        return;
    }
    int values[CTL_COUNT];
    cam_control_values(values);
    jw_obj(&w, NULL);
    jw_str(&w, "sensor", cam_sensor_name());
    ctl_json(&w, "controls", cam_sensor_kind(), values, cam_aec_max());
    jw_obj_end(&w);
    send_json_w(req, &w, buf);
}

static esp_err_t controls_get_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    controls_answer(req);
    return ESP_OK;
}

static void controls_post(httpd_req_t *req, post_t *pb)
{
    size_t len = 0;
    if (!read_body(req, pb->body, sizeof(pb->body), &len)) {
        return;
    }
    jr_pair_t *pairs = pb->pairs;
    const char *err = NULL;
    int n = jr_parse_flat(pb->body, len, pairs, CTL_COUNT, &err);
    if (n < 0) {
        send_error(req, "400 Bad Request", "json", err ? err : "Not a flat JSON object.");
        return;
    }
    // Check every pair first: all or nothing.
    for (int i = 0; i < n; i++) {
        int id = ctl_find(pairs[i].key);
        if (id < 0) {
            char msg[80];
            snprintf(msg, sizeof(msg), "Unknown control: %.40s", pairs[i].key);
            send_error(req, "400 Bad Request", "unknown_control", msg);
            return;
        }
        ctl_desc_t d = ctl_desc(cam_sensor_kind(), (ctl_id_t)id);
        if (id == CTL_AEC_VALUE && cam_aec_max() > 0) {
            d.max = cam_aec_max();
        }
        if ((pairs[i].kind != JR_NUM && pairs[i].kind != JR_BOOL) || !ctl_valid(&d, pairs[i].num)) {
            char msg[96];
            snprintf(msg, sizeof(msg), "%s: a whole number from %d to %d.", d.id, d.min, d.max);
            send_error(req, "400 Bad Request", "bad_value", d.present ? msg : "This sensor lacks this control.");
            return;
        }
    }
    for (int i = 0; i < n; i++) {
        int id = ctl_find(pairs[i].key);
        cam_control_set(id, (int)pairs[i].num);
        char ev[96];
        snprintf(ev, sizeof(ev), "{\"event\":\"control\",\"id\":\"%s\",\"value\":%ld}", pairs[i].key, pairs[i].num);
        av_event(ev);
    }
    controls_answer(req);
}

static esp_err_t controls_post_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    post_t *pb = post_alloc(req);
    if (pb) {
        controls_post(req, pb);
        heap_caps_free(pb);
    }
    return ESP_OK;
}

// ---- /settings ----------------------------------------------------------------------

static void settings_answer(httpd_req_t *req, bool restart_needed)
{
    jw_t w;
    char *buf = json_buf(&w);
    if (!buf) {
        send_error(req, "503 Service Unavailable", "no_memory", "No memory.");
        return;
    }
    settings_t *st = store();
    char name[33];
    store_name(name, sizeof(name));
    char addr[16];
    uint32_t a = st->ap_addr;
    snprintf(addr, sizeof(addr), "%u.%u.%u.%u", (unsigned)(a >> 24), (unsigned)((a >> 16) & 255),
             (unsigned)((a >> 8) & 255), (unsigned)(a & 255));
    jw_obj(&w, NULL);
    jw_str(&w, "name", name);
    jw_str(&w, "mode", st->mode_ap ? "ap" : "wifi");
    jw_str(&w, "ap_address", addr);
    jw_str(&w, "ap_ssid", wifi_ap_ssid());
    jw_str(&w, "size", F0_SIZES[st->size].name);
    jw_int(&w, "quality", st->quality);
    jw_int(&w, "fps_cap", st->fps_cap);
    jw_int(&w, "mic_rate", st->mic_rate);
    jw_int(&w, "video_bias_us", st->video_bias_us);
    jw_int(&w, "networks_stored", store_wifi_count());
    jw_bool(&w, "restart_needed", restart_needed);
    jw_obj_end(&w);
    send_json_w(req, &w, buf);
}

static esp_err_t settings_get_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    settings_answer(req, false);
    return ESP_OK;
}

static void settings_post(httpd_req_t *req, post_t *pb)
{
    size_t len = 0;
    if (!read_body(req, pb->body, sizeof(pb->body), &len)) {
        return;
    }
    jr_pair_t *pairs = pb->pairs;
    const char *err = NULL;
    int n = jr_parse_flat(pb->body, len, pairs, 12, &err);
    if (n < 0) {
        send_error(req, "400 Bad Request", "json", err ? err : "Not a flat JSON object.");
        return;
    }
    // Validate everything, then apply.
    settings_t next = *store();
    bool restart = false, mic_change = false;
    char new_name[33] = "";
    for (int i = 0; i < n; i++) {
        const jr_pair_t *p = &pairs[i];
        if (strcmp(p->key, "name") == 0) {
            if (p->kind != JR_STR || !name_ok(p->str) || strlen(p->str) > 32) {
                send_error(req, "400 Bad Request", "name", "name: 1 to 32 bytes of UTF-8 text, no control characters.");
                return;
            }
            snprintf(new_name, sizeof(new_name), "%s", p->str);
        } else if (strcmp(p->key, "mode") == 0) {
            if (p->kind != JR_STR || (strcmp(p->str, "wifi") != 0 && strcmp(p->str, "ap") != 0)) {
                send_error(req, "400 Bad Request", "mode", "mode: \"wifi\" or \"ap\".");
                return;
            }
            bool ap = strcmp(p->str, "ap") == 0;
            restart |= ap != next.mode_ap;
            next.mode_ap = ap;
        } else if (strcmp(p->key, "ap_address") == 0) {
            uint32_t a;
            if (p->kind != JR_STR || !ipv4_parse(p->str, &a) || !ap_address_ok(a)) {
                send_error(req, "400 Bad Request", "ap_address",
                           "ap_address: a private address such as 10.44.0.1 (a /24 network).");
                return;
            }
            restart |= a != next.ap_addr;
            next.ap_addr = a;
        } else if (strcmp(p->key, "size") == 0) {
            int s = p->kind == JR_STR ? f0_size_find(p->str) : -1;
            if (s < 0 || s > cam_max_size()) {
                send_error(req, "400 Bad Request", "size", "size: one of the sizes in /info.");
                return;
            }
            next.size = s;
        } else if (strcmp(p->key, "quality") == 0) {
            if (p->kind != JR_NUM || p->num < 4 || p->num > 63) {
                send_error(req, "400 Bad Request", "quality", "quality: 4 to 63 (lower is better).");
                return;
            }
            next.quality = (int)p->num;
        } else if (strcmp(p->key, "fps_cap") == 0) {
            if (p->kind != JR_NUM || p->num < 0 || p->num > 30) {
                send_error(req, "400 Bad Request", "fps_cap", "fps_cap: 0 (as fast as the size allows) to 30.");
                return;
            }
            next.fps_cap = (int)p->num;
        } else if (strcmp(p->key, "mic_rate") == 0) {
            if (p->kind != JR_NUM || (p->num != 16000 && p->num != 32000)) {
                send_error(req, "400 Bad Request", "mic_rate", "mic_rate: 16000 or 32000.");
                return;
            }
            mic_change = p->num != next.mic_rate;
            next.mic_rate = (int)p->num;
        } else if (strcmp(p->key, "video_bias_us") == 0) {
            if (p->kind != JR_NUM || p->num < -200000 || p->num > 200000) {
                send_error(req, "400 Bad Request", "video_bias_us", "video_bias_us: -200000 to 200000.");
                return;
            }
            next.video_bias_us = (int)p->num;
        } else if (strcmp(p->key, "ssid") == 0 || strcmp(p->key, "password") == 0 ||
                   strcmp(p->key, "networks") == 0) {
            send_error(req, "400 Bad Request", "usb_only", "Wi-Fi networks are stored over the USB console only.");
            return;
        } else {
            char msg[80];
            snprintf(msg, sizeof(msg), "Unknown setting: %.40s", p->key);
            send_error(req, "400 Bad Request", "unknown_setting", msg);
            return;
        }
    }
    if (mic_change && !mic_set_rate(next.mic_rate)) {
        send_error(req, "409 Conflict", "mic_busy", "The sound rate changes only while no stream or recording runs.");
        return;
    }
    settings_t *st = store();
    st->mode_ap = next.mode_ap;
    st->ap_addr = next.ap_addr;
    st->size = next.size;
    st->quality = next.quality;
    st->fps_cap = next.fps_cap;
    st->mic_rate = next.mic_rate;
    st->video_bias_us = next.video_bias_us;
    store_save();
    if (new_name[0]) {
        store_set_name(new_name);
        wifi_name_changed();
    }
    cam_settings_changed();
    settings_answer(req, restart);
    return;
}

static esp_err_t settings_post_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    post_t *pb = post_alloc(req);
    if (pb) {
        settings_post(req, pb);
        heap_caps_free(pb);
    }
    return ESP_OK;
}

// ---- /pair ------------------------------------------------------------------------------

static esp_err_t pair_handler(httpd_req_t *req)
{
    if (!peer_is_private(req)) {
        send_error(req, "403 Forbidden", "lan_only", "Only clients on the local network are served.");
        return ESP_OK;
    }
    if (!pair_take()) {
        int64_t now = esp_timer_get_time();
        if (now - s_last_auth_fail < 1000000) {
            send_error(req, "429 Too Many Requests", "slow_down", "One failed attempt a second.");
        } else {
            send_error(req, "403 Forbidden", "pairing_closed",
                       "Hold the camera's BOOT button for 3 seconds, then ask again within 60 seconds.");
        }
        s_last_auth_fail = now;
        return ESP_OK;
    }
    char token[33];
    store_token(token);
    char name[33];
    store_name(name, sizeof(name));
    char buf[256];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));
    jw_obj(&w, NULL);
    jw_str(&w, "token", token);
    jw_str(&w, "id", si_id());
    jw_str(&w, "name", name);
    jw_obj_end(&w);
    const char *j = jw_done(&w);
    send_json_text(req, "200 OK", j ? j : "{}");
    secure_zero(token, sizeof(token));
    secure_zero(buf, sizeof(buf));
    return ESP_OK;
}

// ---- /reboot ----------------------------------------------------------------------------

static void reboot_task(void *arg)
{
    (void)arg;
    av_stop("reboot");
    rec_stop_reason("reboot");
    for (int i = 0; i < 50 && (av_busy() || rec_running()); i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

static esp_err_t reboot_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    send_json_text(req, "200 OK", "{\"rebooting\":true}");
    out_msg("Restart asked over HTTP.");
    xTaskCreatePinnedToCore(reboot_task, "reboot", 4096, NULL, 3, NULL, 0);
    return ESP_OK;
}

// ---- /snapshot.jpg ------------------------------------------------------------------------

static esp_err_t snapshot_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    int size, q;
    if (!allowed(req, query) || !parse_pic(req, query, &size, &q, NULL)) {
        return ESP_OK;
    }
    int64_t t0 = esp_timer_get_time();
    cam_status_t cs;
    cam_status(&cs);
    bool shared = (cs.users & (CAM_USER_STREAM | CAM_USER_REC)) != 0;
    uint32_t seq0 = cam_seq_now();
    cam_err_t e = cam_use(CAM_USER_SNAP, size, q);
    if (e != CAM_OK) {
        if (e == CAM_ERR_SIZE) {
            send_error(req, "409 Conflict", "camera_busy",
                       "The camera runs at another size or quality for a stream or a recording: ask without size and q.");
        } else if (e == CAM_ERR_UNSUPPORTED) {
            send_error(req, "400 Bad Request", "size_unsupported", "The sensor cannot make this size.");
        } else {
            send_error(req, "503 Service Unavailable", "no_camera", "No camera was found at start.");
        }
        return ESP_OK;
    }
    cam_frame_t *f = NULL;
    uint32_t after = seq0;
    if (shared && cs.state == CAM_STATE_RUNNING) {
        // A stream or a recording runs: the next frame.
        f = cam_wait(after, 2000);
    } else {
        // The camera starts for this: let auto exposure settle a little.
        f = cam_wait(after, 6000);
        if (f) {
            int64_t first = esp_timer_get_time();
            uint32_t seq = f->seq;
            cam_put(f);
            f = NULL;
            while (esp_timer_get_time() - first < 600000) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            f = cam_wait(seq, 2000);
        }
    }
    cam_unuse(CAM_USER_SNAP);
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "snapshot");
    if (!f) {
        send_error(req, "503 Service Unavailable", "no_frame", "No frame came from the camera.");
        rep_str(&r, "err", "no_frame");
        out_emit(&r);
        return ESP_OK;
    }
    char ts[32];
    snprintf(ts, sizeof(ts), "%lld.%06lld", (long long)(f->t_us / 1000000), (long long)(f->t_us % 1000000));
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Timestamp", ts);
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=\"snapshot.jpg\"");
    int64_t t1 = esp_timer_get_time();
    esp_err_t se = httpd_resp_send(req, (const char *)f->buf, (ssize_t)f->len);
    rep_int(&r, "w", f->w);
    rep_int(&r, "h", f->h);
    rep_fix(&r, "kb", f->len / 1024.0, 1);
    rep_int(&r, "shared", shared ? 1 : 0);
    rep_int(&r, "grab_ms", (t1 - t0) / 1000);
    rep_int(&r, "send_ms", (esp_timer_get_time() - t1) / 1000);
    rep_str(&r, "sent", se == ESP_OK ? "1" : "0");
    cam_put(f);
    out_emit(&r);
    return ESP_OK;
}

// ---- /av and /stream ---------------------------------------------------------------------

static esp_err_t stream_common(httpd_req_t *req, av_kind_t kind)
{
    char query[200];
    get_query(req, query, sizeof(query));
    av_params_t p = {0};
    if (!allowed(req, query) || !parse_pic(req, query, &p.size, &p.quality, &p.fps)) {
        return ESP_OK;
    }
    p.video = kind == AV_KIND_MJPEG ? true : query_flag(query, "video", 1);
    p.audio = kind == AV_KIND_MJPEG ? false : query_flag(query, "audio", 1);
    if (!p.video && !p.audio) {
        send_error(req, "400 Bad Request", "nothing", "Ask for video, audio or both.");
        return ESP_OK;
    }
    av_refusal_t why;
    if (!av_start(req, kind, &p, &why)) {
        send_error(req, status_text(why.status), why.code, why.message);
    }
    return ESP_OK;
}

static esp_err_t av_handler(httpd_req_t *req)
{
    return stream_common(req, AV_KIND_AV);
}

static esp_err_t mjpeg_handler(httpd_req_t *req)
{
    return stream_common(req, AV_KIND_MJPEG);
}

// ---- /rec ------------------------------------------------------------------------------------

static void rec_answer(httpd_req_t *req)
{
    jw_t w;
    char *buf = json_buf(&w);
    if (!buf) {
        send_error(req, "503 Service Unavailable", "no_memory", "No memory.");
        return;
    }
    jw_obj(&w, NULL);
    rec_status_json(&w);
    jw_obj_end(&w);
    send_json_w(req, &w, buf);
}

static esp_err_t rec_start_handler(httpd_req_t *req)
{
    char query[200];
    get_query(req, query, sizeof(query));
    rec_opts_t o = {.secs = 0, .audio = true};
    if (!allowed(req, query) || !parse_pic(req, query, &o.size, &o.quality, NULL)) {
        return ESP_OK;
    }
    char v[16];
    long n;
    if (httpd_query_key_value(query, "secs", v, sizeof(v)) == ESP_OK) {
        if (!args_int(v, 0, 86400, &n)) {
            send_error(req, "400 Bad Request", "secs", "secs: 0 (until stopped) to 86400.");
            return ESP_OK;
        }
        o.secs = (int)n;
    }
    o.audio = query_flag(query, "audio", 1);
    char name[16];
    rec_refusal_t why;
    if (!rec_start(&o, name, sizeof(name), &why)) {
        send_error(req, status_text(why.status), why.code, why.message);
        return ESP_OK;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    rec_answer(req);
    return ESP_OK;
}

static esp_err_t rec_stop_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    if (!rec_running()) {
        send_error(req, "409 Conflict", "not_recording", "No recording runs.");
        return ESP_OK;
    }
    rec_stop();
    for (int i = 0; i < 100 && rec_running(); i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    rec_answer(req);
    return ESP_OK;
}

// ---- /sd/list, /sd/get, /sd/del -------------------------------------------------------

static esp_err_t sdlist_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    const char *err = "no_card";
    char *json = sd_list_json(&err);
    if (!json) {
        send_error(req, "503 Service Unavailable", err, "The microSD card cannot be used.");
        return ESP_OK;
    }
    send_json_text(req, "200 OK", json);
    heap_caps_free(json);
    return ESP_OK;
}

typedef struct {
    httpd_req_t *req;
    char name[16];
    uint64_t start;
    uint64_t end;      // inclusive
    uint64_t total;
    bool partial;
} get_job_t;

// httpd_send may send part of the buffer; a timeout is retried a few times.
static bool send_all(httpd_req_t *req, const char *buf, size_t n)
{
    int timeouts = 0;
    while (n > 0) {
        int s = httpd_send(req, buf, n);
        if (s == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 4) {
            continue;
        }
        if (s <= 0) {
            return false;
        }
        buf += s;
        n -= (size_t)s;
    }
    return true;
}

static void get_task(void *arg)
{
    get_job_t *job = arg;
    httpd_req_t *req = job->req;
    const char *reason = "done";
    char path[300];
    sd_path(job->name, path, sizeof(path));
    bool internal = false;
    const size_t bs = 16384;
    char *data = sd_alloc_io(bs, &internal);
    int fd = data ? open(path, O_RDONLY) : -1;
    uint64_t sent = 0;
    size_t heap_low = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    int64_t t0 = esp_timer_get_time();
    if (fd < 0 || lseek(fd, (off_t)job->start, SEEK_SET) != (off_t)job->start) {
        reason = data ? "open_failed" : "no_memory";
        const char *msg = "HTTP/1.1 500 Internal Server Error\r\nContent-Type: text/plain\r\nContent-Length: 12\r\n\r\n"
                          "read failed\n";
        send_all(req, msg, strlen(msg));
    } else {
        char head[400];
        uint64_t len = job->end - job->start + 1;
        int n;
        if (job->partial) {
            n = snprintf(head, sizeof(head),
                         "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
                         "Content-Length: %llu\r\nContent-Range: bytes %llu-%llu/%llu\r\nAccept-Ranges: bytes\r\n"
                         "Cache-Control: no-store\r\nContent-Disposition: attachment; filename=\"%s\"\r\n\r\n",
                         (unsigned long long)len, (unsigned long long)job->start, (unsigned long long)job->end,
                         (unsigned long long)job->total, job->name);
        } else {
            n = snprintf(head, sizeof(head),
                         "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %llu\r\n"
                         "Accept-Ranges: bytes\r\nCache-Control: no-store\r\n"
                         "Content-Disposition: attachment; filename=\"%s\"\r\n\r\n",
                         (unsigned long long)len, job->name);
        }
        if (!send_all(req, head, (size_t)n)) {
            reason = "client_closed";
        } else {
            while (sent < len) {
                if (s_stop_get) {
                    reason = "stop";
                    break;
                }
                size_t want = len - sent < bs ? (size_t)(len - sent) : bs;
                ssize_t got = read(fd, data, want);
                if (got <= 0) {
                    reason = "read_error";
                    break;
                }
                if (!send_all(req, data, (size_t)got)) {
                    reason = "client_closed";
                    break;
                }
                sent += (uint64_t)got;
                size_t h = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                if (h < heap_low) {
                    heap_low = h;
                }
            }
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    if (data) {
        heap_caps_free(data);
    }
    sd_release();
    double secs = (esp_timer_get_time() - t0) / 1e6;
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sdget");
    rep_str(&r, "name", job->name);
    rep_int(&r, "start", (long long)job->start);
    rep_int(&r, "bytes", (long long)sent);
    rep_int(&r, "of", (long long)job->total);
    rep_fix(&r, "secs", secs, 2);
    rep_fix(&r, "MBps", secs > 0 ? sent / secs / 1e6 : 0, 3);
    rep_int(&r, "heap_int_low", (long long)(heap_low / 1024));
    rep_fix(&r, "temp", si_temp_c(), 1);
    rep_str(&r, "reason", reason);
    out_emit(&r);
    httpd_req_async_handler_complete(req);
    free(job);
    s_get_busy = false;
    vTaskDelete(NULL);
}

// "bytes=a-b", "bytes=a-" or "bytes=-n". False when not satisfiable.
static bool parse_range(const char *h, uint64_t total, uint64_t *start, uint64_t *end)
{
    if (strncmp(h, "bytes=", 6) != 0 || total == 0) {
        return false;
    }
    const char *p = h + 6;
    char *q;
    if (*p == '-') {
        unsigned long long n = strtoull(p + 1, &q, 10);
        if (q == p + 1 || n == 0) {
            return false;
        }
        *start = n >= total ? 0 : total - n;
        *end = total - 1;
        return true;
    }
    unsigned long long a = strtoull(p, &q, 10);
    if (q == p || *q != '-' || a >= total) {
        return false;
    }
    p = q + 1;
    unsigned long long b = total - 1;
    if (*p) {
        b = strtoull(p, &q, 10);
        if (q == p || b < a) {
            return false;
        }
        if (b >= total) {
            b = total - 1;
        }
    }
    *start = a;
    *end = b;
    return true;
}

static esp_err_t sdget_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    char name[32] = "";
    char path[300];
    if (httpd_query_key_value(query, "f", name, sizeof(name)) != ESP_OK || !sd_path(name, path, sizeof(path))) {
        send_error(req, "400 Bad Request", "name", "f: a recording's name (see /sd/list).");
        return ESP_OK;
    }
    if (rec_is_file(name)) {
        send_error(req, "409 Conflict", "recording", "This file is being recorded.");
        return ESP_OK;
    }
    if (s_get_busy) {
        send_error(req, "409 Conflict", "busy", "A download already runs.");
        return ESP_OK;
    }
    const char *err = "no_card";
    if (!sd_acquire(&err)) {
        send_error(req, "503 Service Unavailable", err, "The microSD card cannot be used.");
        return ESP_OK;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        sd_release();
        send_error(req, "404 Not Found", "not_found", "No such recording.");
        return ESP_OK;
    }
    get_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        sd_release();
        send_error(req, "503 Service Unavailable", "no_memory", "No memory.");
        return ESP_OK;
    }
    snprintf(job->name, sizeof(job->name), "%s", name);
    job->total = (uint64_t)st.st_size;
    job->end = job->total ? job->total - 1 : 0;
    char range[64];
    if (httpd_req_get_hdr_value_str(req, "Range", range, sizeof(range)) == ESP_OK) {
        if (!parse_range(range, job->total, &job->start, &job->end)) {
            char cr[48];
            snprintf(cr, sizeof(cr), "bytes */%llu", (unsigned long long)job->total);
            httpd_resp_set_hdr(req, "Content-Range", cr);
            send_error(req, "416 Range Not Satisfiable", "range", "Bad range.");
            free(job);
            sd_release();
            return ESP_OK;
        }
        job->partial = true;
    }
    if (job->total == 0) {
        free(job);
        sd_release();
        httpd_resp_set_type(req, "application/octet-stream");
        httpd_resp_send(req, "", 0);
        return ESP_OK;
    }
    if (httpd_req_async_handler_begin(req, &job->req) != ESP_OK) {
        free(job);
        sd_release();
        send_error(req, "503 Service Unavailable", "server_busy", "The server is busy.");
        return ESP_OK;
    }
    s_get_busy = true;
    s_stop_get = false;
    if (xTaskCreatePinnedToCore(get_task, "sdget", 5120, job, 4, NULL, 0) != pdPASS) {
        httpd_req_async_handler_complete(job->req);
        free(job);
        sd_release();
        s_get_busy = false;
    }
    return ESP_OK;
}

static esp_err_t sddel_handler(httpd_req_t *req)
{
    char query[160];
    get_query(req, query, sizeof(query));
    if (!allowed(req, query)) {
        return ESP_OK;
    }
    char name[32] = "";
    if (httpd_query_key_value(query, "f", name, sizeof(name)) != ESP_OK ||
        (strcmp(name, "all") != 0 && !sd_name_ok(name))) {
        send_error(req, "400 Bad Request", "name", "f: a recording's name, or all.");
        return ESP_OK;
    }
    if (rec_is_file(name)) {
        send_error(req, "409 Conflict", "recording", "This file is being recorded.");
        return ESP_OK;
    }
    if (s_get_busy) {
        send_error(req, "409 Conflict", "busy", "A download runs.");
        return ESP_OK;
    }
    int n = sd_rm(name);
    char msg[48];
    snprintf(msg, sizeof(msg), "{\"deleted\":%d}", n);
    if (n > 0 || strcmp(name, "all") == 0) {
        send_json_text(req, "200 OK", msg);
    } else {
        send_error(req, "404 Not Found", "not_found", "No such recording.");
    }
    return ESP_OK;
}

// ---- server ----------------------------------------------------------------------------

void http_print_urls(bool with_token)
{
    if (!wifi_reachable()) {
        out_msg("HTTP: waiting for Wi-Fi.");
        return;
    }
    const char *ip = wifi_ip();
    char token[33];
    store_token(token);
    const char *t = with_token ? token : "TOKEN";
    out_msg("  Status:   http://%s/status?t=%s", ip, t);
    out_msg("  Stream:   http://%s/stream?t=%s", ip, t);
    out_msg("  Snapshot: http://%s/snapshot.jpg?t=%s", ip, t);
    out_msg("  Also:     http://%s.local/ (mDNS)", wifi_hostname());
    if (!with_token) {
        out_msg("  (token show prints the token)");
    }
    secure_zero(token, sizeof(token));
}

void http_start(void)
{
    if (s_server) {
        return;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.max_open_sockets = 6;
    cfg.lru_purge_enable = true;
    cfg.core_id = 0;
    cfg.stack_size = 7168;
    cfg.max_uri_handlers = 20;
    cfg.recv_wait_timeout = 5;
    cfg.send_wait_timeout = 5;
    if (httpd_start(&s_server, &cfg) != ESP_OK) {
        s_server = NULL;
        out_msg("HTTP server did not start.");
        return;
    }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = root_handler},
        {.uri = "/info", .method = HTTP_GET, .handler = info_handler},
        {.uri = "/status", .method = HTTP_GET, .handler = status_handler},
        {.uri = "/controls", .method = HTTP_GET, .handler = controls_get_handler},
        {.uri = "/controls", .method = HTTP_POST, .handler = controls_post_handler},
        {.uri = "/settings", .method = HTTP_GET, .handler = settings_get_handler},
        {.uri = "/settings", .method = HTTP_POST, .handler = settings_post_handler},
        {.uri = "/pair", .method = HTTP_POST, .handler = pair_handler},
        {.uri = "/reboot", .method = HTTP_POST, .handler = reboot_handler},
        {.uri = "/snapshot.jpg", .method = HTTP_GET, .handler = snapshot_handler},
        {.uri = "/stream", .method = HTTP_GET, .handler = mjpeg_handler},
        {.uri = "/av", .method = HTTP_GET, .handler = av_handler},
        {.uri = "/rec/start", .method = HTTP_POST, .handler = rec_start_handler},
        {.uri = "/rec/stop", .method = HTTP_POST, .handler = rec_stop_handler},
        {.uri = "/sd/list", .method = HTTP_GET, .handler = sdlist_handler},
        {.uri = "/sd/get", .method = HTTP_GET, .handler = sdget_handler},
        {.uri = "/sd/del", .method = HTTP_POST, .handler = sddel_handler},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_server, &uris[i]);
    }
}

void http_stop_all(void)
{
    av_stop("stop");
    s_stop_get = true;
}
