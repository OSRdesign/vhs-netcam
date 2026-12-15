#include "cli.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "args.h"
#include "av.h"
#include "cam.h"
#include "config.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "health.h"
#include "http.h"
#include "lineedit.h"
#include "mic.h"
#include "netrules.h"
#include "out.h"
#include "pair.h"
#include "rec.h"
#include "sd.h"
#include "store.h"
#include "sysinfo.h"
#include "wifi.h"

static void help(void)
{
    out_msg("Commands (options are key=value):");
    out_msg("  info | status              the camera's state (no secrets)");
    out_msg("  wifi add                   store a home network (asks name and password, shows neither)");
    out_msg("  wifi list | wifi forget <slot>|all | scan   stored slots, and which are in range");
    out_msg("  mode wifi|ap               home networks or the camera's own network (at the next start)");
    out_msg("  ap address <a.b.c.1> | ap show   the own network's address; its name and passphrase");
    out_msg("  name <text>                the camera's name");
    out_msg("  token show | token new     the pairing token (new: every paired deck must pair again)");
    out_msg("  pair | pair close          open / close the pairing window (as BOOT held 3 s)");
    out_msg("  rec start [secs=0] [size=XGA] [q=12] [audio=1] | rec stop | rec");
    out_msg("  sd info | sd ls | sd umount | sdsum <file> | sdrm <file>|all   recordings on the card");
    out_msg("  stats every=<s> | stats off | mem [mark] | tasks   memory, temperature, stack headroom");
    out_msg("  cam | cam fault            camera state; fault: stop the sensor to test the watchdog");
    out_msg("  test nojoin | test temp <C>|off | test dmafix on|off   test hooks");
    out_msg("  stop | reboot | help");
}

static void bad_option(const char *word)
{
    out_msg("Not understood: %s (type help)", word);
}

static void cmd_info(void)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "info");
    rep_str(&r, "fw", esp_app_get_description()->version);
    rep_str(&r, "id", si_id());
    rep_str(&r, "mode", store()->mode_ap ? "ap" : "wifi");
    rep_str(&r, "wifi", wifi_state_name());
    rep_int(&r, "networks", store_wifi_count());
    rep_str(&r, "ip", wifi_ip());
    rep_str(&r, "host", wifi_hostname());
    rep_int(&r, "rssi", wifi_rssi());
    rep_int(&r, "ch", wifi_channel());
    rep_str(&r, "ps", wifi_power_save());
    rep_str(&r, "sensor", cam_sensor_name());
    rep_int(&r, "mic", mic_ok() ? 1 : 0);
    rep_int(&r, "stream", av_busy() ? 1 : 0);
    rep_int(&r, "rec", rec_running() ? 1 : 0);
    rep_str(&r, "thermal", th_name(health_thermal()));
    si_rep_temp_up(&r);
    out_emit(&r);
    char name[33];
    store_name(name, sizeof(name));
    out_msg("Name: %s", name);
    si_emit_mem("info");
    http_print_urls(false);
}

static void cmd_cam(void)
{
    cam_status_t cs;
    cam_status(&cs);
    char users[32];
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "cam");
    rep_str(&r, "state", cam_state_name(cs.state));
    rep_str(&r, "sensor", cs.sensor);
    rep_str(&r, "size", F0_SIZES[cs.size].name);
    rep_int(&r, "q", cs.quality);
    rep_fix(&r, "fps", cs.fps, 2);
    rep_fix(&r, "kb_avg", cs.kb_avg, 1);
    rep_fix(&r, "cap_now", cs.fps_cap_eff, 1);
    rep_str(&r, "users", cam_users_text(cs.users, users, sizeof(users)));
    rep_int(&r, "frames", cs.frames);
    rep_int(&r, "dropped", cs.dropped);
    rep_int(&r, "bad", cs.bad);
    rep_int(&r, "timeouts", cs.timeouts);
    rep_int(&r, "restarts", cs.restarts);
    char ch[16];
    rep_str(&r, "dma", cam_dma_channels(ch, sizeof(ch)));
    rep_int(&r, "dma_cleared", cam_stale_cleared());
    out_emit(&r);
}

// WPA2/WPA3 personal: 8 to 63 characters, or a raw 256-bit key in 64 hex digits.
static bool password_ok(const char *p)
{
    size_t n = strlen(p);
    if (n >= 8 && n <= 63) {
        return true;
    }
    if (n == 64) {
        for (size_t i = 0; i < n; i++) {
            if (!isxdigit((unsigned char)p[i])) {
                return false;
            }
        }
        return true;
    }
    return false;
}

static void wifi_add(void)
{
    // Neither the name nor the password is echoed, printed or logged: a
    // captured console log must never hold them.
    int slot = store_wifi_free_slot();
    if (slot < 0) {
        out_msg("All %d slots are used: wifi forget <slot> first (wifi list).", WIFI_SLOTS);
        return;
    }
    char ssid[LE_MAX + 1];
    char pass[LE_MAX + 1];
    out_msg("Typing is not shown at the next two prompts. Enter alone cancels.");
    if (!out_readline("Network name (SSID): ", ssid, sizeof(ssid), true)) {
        out_msg("Cancelled.");
        return;
    }
    size_t n = strlen(ssid);
    if (n == 0) {
        out_msg("Cancelled. Nothing saved.");
        return;
    }
    if (n > 32) {
        out_msg("The name must be 1 to 32 characters (it was %u). Nothing saved.", (unsigned)n);
        secure_zero(ssid, sizeof(ssid));
        return;
    }
    out_msg("Name: %u characters.", (unsigned)n);
    if (!out_readline("Password: ", pass, sizeof(pass), true) || pass[0] == '\0') {
        out_msg("Cancelled. Nothing saved.");
        secure_zero(ssid, sizeof(ssid));
        secure_zero(pass, sizeof(pass));
        return;
    }
    if (!password_ok(pass)) {
        out_msg("A Wi-Fi password has 8 to 63 characters. Nothing saved.");
    } else if (store_wifi_set(slot, ssid, pass)) {
        out_msg("Saved in slot %d.", slot);
        if (wifi_state() == WIFI_ST_AP) {
            out_msg("The camera's own network runs: the network is used at the next start (reboot).");
        } else {
            out_msg("Joining: wait for the wifi line that says connected.");
            wifi_networks_changed();
        }
    } else {
        out_msg("Could not save to flash.");
    }
    secure_zero(ssid, sizeof(ssid));
    secure_zero(pass, sizeof(pass));
}

static void wifi_list(void)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "wifi_list");
    for (int i = 0; i < WIFI_SLOTS; i++) {
        char key[8];
        snprintf(key, sizeof(key), "slot%d", i);
        rep_str(&r, key, !store_wifi_used(i) ? "empty" : (wifi_joined_slot() == i ? "joined" : "stored"));
    }
    out_emit(&r);
    out_msg("Names are not shown. scan tells which stored slots are in range.");
}

static void cmd_wifi(int argc, char **argv)
{
    if (argc == 1 || (argc == 2 && strcmp(argv[1], "list") == 0)) {
        wifi_list();
    } else if (strcmp(argv[1], "add") == 0 && argc == 2) {
        wifi_add();
    } else if (strcmp(argv[1], "add") == 0) {
        out_msg("Type 'wifi add' alone: the name is asked next, so it is not shown.");
    } else if (strcmp(argv[1], "forget") == 0 && argc == 3) {
        long slot;
        if (strcmp(argv[2], "all") == 0) {
            for (int i = 0; i < WIFI_SLOTS; i++) {
                store_wifi_erase(i);
            }
            out_msg("Every stored network is erased.");
        } else if (args_int(argv[2], 0, WIFI_SLOTS - 1, &slot)) {
            store_wifi_erase((int)slot);
            out_msg("Slot %ld is erased.", slot);
        } else {
            out_msg("wifi forget <0-%d>|all", WIFI_SLOTS - 1);
            return;
        }
        wifi_networks_changed();
    } else {
        bad_option(argv[1]);
    }
}

static void cmd_mode(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "wifi") != 0 && strcmp(argv[1], "ap") != 0)) {
        out_msg("mode wifi | mode ap   (now: %s, running: %s)", store()->mode_ap ? "ap" : "wifi",
                wifi_active_mode());
        return;
    }
    store()->mode_ap = strcmp(argv[1], "ap") == 0;
    store_save();
    out_msg("Mode %s is stored. It applies at the next start (reboot).", argv[1]);
}

static void cmd_ap(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "address") == 0) {
        uint32_t a;
        if (!ipv4_parse(argv[2], &a) || !ap_address_ok(a)) {
            out_msg("A private address such as 10.44.0.1 (the camera's own network is a /24).");
            return;
        }
        store()->ap_addr = a;
        store_save();
        out_msg("Stored. It applies at the next start (reboot).");
    } else if (argc == 2 && strcmp(argv[1], "show") == 0) {
        uint32_t a = store()->ap_addr;
        out_msg("Own network: %s, passphrase %s, address %u.%u.%u.%u", wifi_ap_ssid(), store()->ap_pass,
                (unsigned)(a >> 24), (unsigned)((a >> 16) & 255), (unsigned)((a >> 8) & 255), (unsigned)(a & 255));
    } else {
        out_msg("ap address <a.b.c.1> | ap show");
    }
}

static void cmd_name(const char *rest)
{
    while (*rest == ' ' || *rest == '\t') {
        rest++;
    }
    if (!*rest) {
        char name[33];
        store_name(name, sizeof(name));
        out_msg("Name: %s", name);
        return;
    }
    if (!store_set_name(rest)) {
        out_msg("A name has 1 to 32 bytes of UTF-8 text without control characters.");
        return;
    }
    wifi_name_changed();
    out_msg("Name stored.");
}

static void cmd_token(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "show") == 0) {
        char token[33];
        store_token(token);
        char buf[REP_LINE_MAX];
        rep_t r;
        rep_begin(&r, buf, sizeof(buf), "token");
        rep_str(&r, "token", token);
        out_emit(&r);
        secure_zero(token, sizeof(token));
        http_print_urls(true);
    } else if (argc == 2 && strcmp(argv[1], "new") == 0) {
        store_new_token();
        av_stop("token_changed");
        out_msg("A new token is stored. Paired decks must pair again (token show prints it).");
    } else {
        out_msg("token show | token new");
    }
}

static bool opt_int(int argc, char **argv, int from, const char *key, long min, long max, long *val)
{
    const char *s = args_get(argc, argv, from, key);
    if (!s) {
        return true;
    }
    if (!args_int(s, min, max, val)) {
        out_msg("%s must be a whole number from %ld to %ld", key, min, max);
        return false;
    }
    return true;
}

static void cmd_rec(int argc, char **argv)
{
    if (argc == 1) {
        char buf[1024];
        jw_t w;
        jw_init(&w, buf, sizeof(buf));
        jw_obj(&w, NULL);
        rec_status_json(&w);
        jw_obj_end(&w);
        const char *j = jw_done(&w);
        out_msg("%s", j ? j : "-");
        return;
    }
    if (strcmp(argv[1], "stop") == 0) {
        if (!rec_running()) {
            out_msg("No recording runs.");
        }
        rec_stop();
        return;
    }
    if (strcmp(argv[1], "start") != 0) {
        bad_option(argv[1]);
        return;
    }
    static const char *const keys[] = {"secs", "size", "q", "audio", NULL};
    const char *bad = NULL;
    if (!args_check_keys(argc, argv, 2, keys, &bad)) {
        bad_option(bad);
        return;
    }
    rec_opts_t o = {.secs = 0, .size = -1, .quality = -1, .audio = true};
    long v = 0;
    if (!opt_int(argc, argv, 2, "secs", 0, 86400, &v)) {
        return;
    }
    o.secs = (int)v;
    v = -1;
    if (!opt_int(argc, argv, 2, "q", 4, 63, &v)) {
        return;
    }
    o.quality = (int)v;
    v = 1;
    if (!opt_int(argc, argv, 2, "audio", 0, 1, &v)) {
        return;
    }
    o.audio = v != 0;
    const char *s = args_get(argc, argv, 2, "size");
    if (s && (o.size = f0_size_find(s)) < 0) {
        out_msg("size: QVGA VGA SVGA XGA HD SXGA UXGA FHD QXGA");
        return;
    }
    char name[16];
    rec_refusal_t why;
    if (rec_start(&o, name, sizeof(name), &why)) {
        out_msg("Recording to /%s/%s.", SD_REC_DIR, name);
    } else {
        out_msg("Not started (%s): %s", why.code, why.message);
    }
}

static void cmd_sd(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "info") == 0) {
        sd_emit_info();
    } else if (argc == 2 && strcmp(argv[1], "ls") == 0) {
        sd_list();
    } else if (argc == 2 && strcmp(argv[1], "umount") == 0) {
        if (!sd_mounted()) {
            out_msg("The card is not mounted.");
        } else if (!sd_unmount_now()) {
            out_msg("The card is in use (a recording, a download or a checksum).");
        }
    } else {
        out_msg("sd info | sd ls | sd umount");
    }
}

static void cmd_stats(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "off") == 0) {
        health_stats_every(0);
        return;
    }
    long every = 0;
    const char *s = args_get(argc, argv, 1, "every");
    if (argc != 2 || !s || !args_int(s, 1, 3600, &every)) {
        out_msg("stats every=<seconds> | stats off");
        return;
    }
    health_stats_every((int)every);
}

static void cmd_test(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "nojoin") == 0) {
        if (wifi_test_nojoin()) {
            out_msg("Test: at the next start (reboot) no network is joined; the own network follows after %d s.",
                    DEF_FALLBACK_S);
        } else {
            out_msg("Could not store the test flag.");
        }
    } else if (argc == 3 && strcmp(argv[1], "temp") == 0) {
        if (strcmp(argv[2], "off") == 0) {
            health_fake_temp(NAN);
            out_msg("Test: the chip's sensor again.");
            return;
        }
        long c;
        if (!args_int(argv[2], 0, 120, &c)) {
            out_msg("test temp <0-120>|off");
            return;
        }
        health_fake_temp((float)c);
        out_msg("Test: the thermal guard reads %ld C.", c);
    } else if (argc == 3 && strcmp(argv[1], "dmafix") == 0 &&
               (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
        cam_debug_dma_fix(strcmp(argv[2], "on") == 0);
        out_msg("Test: the camera's stale DMA channel is %s after a stop.",
                strcmp(argv[2], "on") == 0 ? "cleared" : "left in place (as in F0)");
    } else {
        out_msg("test nojoin | test temp <C>|off | test dmafix on|off");
    }
}

// The least free stack each task has had (bytes); a low number means its stack
// is too small.
static void cmd_tasks(void)
{
    static const char *const names[] = {"httpd", "av", "cam", "mic", "wifi", "health", "rec", "recw",
                                        "sdidle", "sdget", "sdsum", "button", "led", "main"};
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "stacks");
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        TaskHandle_t h = xTaskGetHandle(names[i]);
        if (h) {
            rep_int(&r, names[i], (long long)uxTaskGetStackHighWaterMark(h));
        }
    }
    out_emit(&r);
}

static void run_line(char *line)
{
    char raw[LE_MAX + 1];
    snprintf(raw, sizeof(raw), "%s", line);
    char *argv[ARGS_MAX];
    int argc = args_split(line, argv, ARGS_MAX);
    if (argc == 0) {
        return;
    }
    const char *c = argv[0];
    if (strcmp(c, "help") == 0 || strcmp(c, "?") == 0) {
        help();
    } else if (strcmp(c, "info") == 0) {
        cmd_info();
    } else if (strcmp(c, "status") == 0) {
        cmd_cam();
        si_emit_mem("status");
    } else if (strcmp(c, "mem") == 0) {
        if (argc == 2 && strcmp(argv[1], "mark") == 0) {
            si_mem_mark();
            out_msg("Memory minimum counts from now.");
        }
        si_emit_mem(argc == 2 ? argv[1] : "cmd");
    } else if (strcmp(c, "wifi") == 0) {
        cmd_wifi(argc, argv);
    } else if (strcmp(c, "scan") == 0) {
        wifi_scan_report();
    } else if (strcmp(c, "mode") == 0) {
        cmd_mode(argc, argv);
    } else if (strcmp(c, "ap") == 0) {
        cmd_ap(argc, argv);
    } else if (strcmp(c, "name") == 0) {
        const char *rest = raw;
        while (*rest == ' ' || *rest == '\t') {
            rest++;
        }
        cmd_name(rest + 4);
    } else if (strcmp(c, "token") == 0) {
        cmd_token(argc, argv);
    } else if (strcmp(c, "pair") == 0) {
        if (argc == 2 && strcmp(argv[1], "close") == 0) {
            pair_close();
            out_msg("Pairing window closed.");
        } else {
            pair_open();
        }
    } else if (strcmp(c, "rec") == 0) {
        cmd_rec(argc, argv);
    } else if (strcmp(c, "sd") == 0) {
        cmd_sd(argc, argv);
    } else if (strcmp(c, "sdsum") == 0) {
        if (argc != 2 || !sd_sum_start(argv[1])) {
            out_msg("sdsum <rec-NNNN.vrec> (not the one being recorded; one job at a time)");
        }
    } else if (strcmp(c, "sdrm") == 0) {
        if (argc != 2) {
            out_msg("sdrm <rec-NNNN.vrec> | sdrm all");
        } else {
            out_msg("Deleted %d file(s).", sd_rm(argv[1]));
        }
    } else if (strcmp(c, "stats") == 0) {
        cmd_stats(argc, argv);
    } else if (strcmp(c, "cam") == 0) {
        if (argc == 2 && strcmp(argv[1], "fault") == 0) {
            out_msg(cam_debug_fault() ? "Sensor put into standby: the watchdog should restart it within about 4 s."
                                      : "Only while the camera runs (start a stream first).");
        } else {
            cmd_cam();
        }
    } else if (strcmp(c, "test") == 0) {
        cmd_test(argc, argv);
    } else if (strcmp(c, "tasks") == 0) {
        cmd_tasks();
    } else if (strcmp(c, "stop") == 0) {
        http_stop_all();
        rec_stop();
        sd_stop();
        out_msg("Stopping what runs.");
    } else if (strcmp(c, "reboot") == 0) {
        out_msg("Restarting.");
        av_stop("reboot");
        rec_stop_reason("reboot");
        for (int i = 0; i < 50 && (av_busy() || rec_running()); i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else {
        out_msg("Unknown command: %s (type help)", c);
    }
}

void cli_run(void)
{
    char line[LE_MAX + 1];
    for (;;) {
        if (out_readline("> ", line, sizeof(line), false)) {
            run_line(line);
        }
    }
}
