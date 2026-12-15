#include "cli.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "args.h"
#include "cam.h"
#include "config.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "http.h"
#include "lineedit.h"
#include "mic.h"
#include "net.h"
#include "netperf.h"
#include "out.h"
#include "probe.h"
#include "rec.h"
#include "sd.h"
#include "sysinfo.h"

static void help(void)
{
    out_msg("Commands (options are key=value, lists are comma-separated):");
    out_msg("  info                       firmware, Wi-Fi, temperature, the stream URLs");
    out_msg("  wifi add                   store the home network (asks name and password, shows neither)");
    out_msg("  wifi forget | wifi ps none|min | wifi");
    out_msg("  sweep [secs=10] [xclk=20] [sizes=all] [q=10,12,15] [fb=2] [warm=1000]");
    out_msg("                             frame rate per size, quality and XCLK (MHz)");
    out_msg("  soak [min=10] [size=HD] [q=12] [xclk=20] [every=5]   camera running, temperature trend");
    out_msg("  mic [secs=5] [rate=16000]  microphone level each second (secs=0: until stop)");
    out_msg("  tcp host=<deck address> [port=5001] [secs=10]   send to 'nc -l 5001 > /dev/null'");
    out_msg("  stats every=<s> | stats off   a status line every few seconds");
    out_msg("  sd mount [khz=20000] [mode=spi|sdmmc] | sd info | sd ls [/] | sd umount   microSD (never formatted)");
    out_msg("  sdbench [mib=8] [bs=4096,16384,32768,65536] [src=int|psram|both] [read=1]");
    out_msg("  rec [secs=300] [size=HD] [q=12] [xclk=20] [fb=2] [fps=0] [mic=1] [rate=16000]");
    out_msg("      [bs=32768] [ring=2048] [sync=5] [wsrc=int|psram]   record to /" SD_PROBE_DIR "/");
    out_msg("  sdsum <file> | sdrm <file>|all   SHA-256 of / delete a probe file");
    out_msg("  mem | stop | reboot | help");
    out_msg("Sizes: QVGA VGA SVGA XGA HD SXGA UXGA FHD QXGA (or 1280x720), all");
}

static void bad_option(const char *word)
{
    out_msg("Not understood: %s (type help)", word);
}

static bool check_keys(int argc, char **argv, const char *const *keys)
{
    const char *bad = NULL;
    if (!args_check_keys(argc, argv, 1, keys, &bad)) {
        bad_option(bad);
        return false;
    }
    return true;
}

// Reads an optional integer option; false (and a message) when it is bad.
static bool opt_int(int argc, char **argv, const char *key, long min, long max, long *val)
{
    const char *s = args_get(argc, argv, 1, key);
    if (!s) {
        return true;
    }
    if (!args_int(s, min, max, val)) {
        out_msg("%s must be a whole number from %ld to %ld", key, min, max);
        return false;
    }
    return true;
}

static void info(void)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "info");
    rep_str(&r, "fw", esp_app_get_description()->version);
    rep_str(&r, "id", si_id());
    rep_str(&r, "wifi", net_has_network() ? "stored" : "none");
    rep_str(&r, "state", net_connected() ? "connected" : "offline");
    rep_str(&r, "ip", net_ip());
    rep_int(&r, "rssi", net_rssi());
    rep_int(&r, "ch", net_channel());
    rep_str(&r, "ps", net_power_save());
    rep_str(&r, "cam", cam_owner());
    rep_int(&r, "mic", mic_running() ? 1 : 0);
    rep_int(&r, "sd", sd_mounted() ? 1 : 0);
    rep_int(&r, "rec", rec_running() ? 1 : 0);
    si_rep_temp_up(&r);
    out_emit(&r);
    si_emit_mem("info");
    http_print_urls();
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
    } else if (net_save(ssid, pass)) {
        out_msg("Saved. Joining the network: wait for the wifi line that says connected.");
    } else {
        out_msg("Could not save to flash.");
    }
    secure_zero(ssid, sizeof(ssid));
    secure_zero(pass, sizeof(pass));
}

static void cmd_wifi(int argc, char **argv)
{
    if (argc == 1) {
        info();
        return;
    }
    if (strcmp(argv[1], "add") == 0 && argc == 2) {
        wifi_add();
    } else if (strcmp(argv[1], "forget") == 0 && argc == 2) {
        net_forget();
        out_msg("The stored network is erased.");
    } else if (strcmp(argv[1], "ps") == 0 && argc == 3) {
        if (net_set_power_save(argv[2])) {
            out_msg("Wi-Fi power save: %s", net_power_save());
        } else {
            out_msg("wifi ps none | wifi ps min");
        }
    } else if (strcmp(argv[1], "add") == 0) {
        out_msg("Type 'wifi add' alone: the name is asked next, so it is not shown.");
    } else {
        bad_option(argv[1]);
    }
}

static void cmd_sweep(int argc, char **argv)
{
    static const char *const keys[] = {"secs", "xclk", "sizes", "q", "fb", "warm", NULL};
    if (!check_keys(argc, argv, keys)) {
        return;
    }
    sweep_args_t a = {.secs = DEF_SWEEP_SECS, .warm_ms = DEF_WARM_MS, .fb = DEF_FB_COUNT};
    a.xclk[0] = DEF_XCLK_MHZ;
    a.n_xclk = 1;
    a.q[0] = 10;
    a.q[1] = 12;
    a.q[2] = 15;
    a.n_q = 3;
    a.n_sizes = f0_size_list("all", a.sizes, SWEEP_MAX_LIST);

    long v = a.secs;
    if (!opt_int(argc, argv, "secs", 1, 600, &v)) {
        return;
    }
    a.secs = (int)v;
    v = a.warm_ms;
    if (!opt_int(argc, argv, "warm", 0, 10000, &v)) {
        return;
    }
    a.warm_ms = (int)v;
    v = a.fb;
    if (!opt_int(argc, argv, "fb", 1, 3, &v)) {
        return;
    }
    a.fb = (int)v;
    const char *s;
    if ((s = args_get(argc, argv, 1, "xclk")) &&
        (a.n_xclk = args_int_list(s, 5, 40, a.xclk, SWEEP_MAX_LIST)) < 0) {
        out_msg("xclk: MHz from 5 to 40, e.g. xclk=10,16,20");
        return;
    }
    if ((s = args_get(argc, argv, 1, "q")) && (a.n_q = args_int_list(s, 0, 63, a.q, SWEEP_MAX_LIST)) < 0) {
        out_msg("q: JPEG quality from 0 to 63 (lower is better), e.g. q=10,12,15");
        return;
    }
    if ((s = args_get(argc, argv, 1, "sizes")) && (a.n_sizes = f0_size_list(s, a.sizes, SWEEP_MAX_LIST)) < 0) {
        out_msg("sizes: QVGA VGA SVGA XGA HD SXGA UXGA FHD QXGA or all, e.g. sizes=VGA,HD");
        return;
    }
    if (!probe_start_sweep(&a)) {
        out_msg("The camera is in use (%s). Type stop first.", cam_owner());
    }
}

static void cmd_soak(int argc, char **argv)
{
    static const char *const keys[] = {"min", "size", "q", "xclk", "every", "fb", NULL};
    if (!check_keys(argc, argv, keys)) {
        return;
    }
    soak_args_t a = {.minutes = 10, .size = f0_size_find("HD"), .q = DEF_QUALITY, .xclk = DEF_XCLK_MHZ,
                     .fb = DEF_FB_COUNT, .every = DEF_REPORT_S};
    long v;
    v = a.minutes;
    if (!opt_int(argc, argv, "min", 1, 240, &v)) {
        return;
    }
    a.minutes = (int)v;
    v = a.q;
    if (!opt_int(argc, argv, "q", 0, 63, &v)) {
        return;
    }
    a.q = (int)v;
    v = a.xclk;
    if (!opt_int(argc, argv, "xclk", 5, 40, &v)) {
        return;
    }
    a.xclk = (int)v;
    v = a.every;
    if (!opt_int(argc, argv, "every", 1, 600, &v)) {
        return;
    }
    a.every = (int)v;
    v = a.fb;
    if (!opt_int(argc, argv, "fb", 1, 3, &v)) {
        return;
    }
    a.fb = (int)v;
    const char *s = args_get(argc, argv, 1, "size");
    if (s && (a.size = f0_size_find(s)) < 0) {
        out_msg("size: QVGA VGA SVGA XGA HD SXGA UXGA FHD QXGA");
        return;
    }
    if (!probe_start_soak(&a)) {
        out_msg("The camera is in use (%s). Type stop first.", cam_owner());
    }
}

static void cmd_mic(int argc, char **argv)
{
    static const char *const keys[] = {"secs", "rate", NULL};
    if (!check_keys(argc, argv, keys)) {
        return;
    }
    long secs = 5, rate = DEF_MIC_RATE;
    if (!opt_int(argc, argv, "secs", 0, 3600, &secs) || !opt_int(argc, argv, "rate", 8000, 48000, &rate)) {
        return;
    }
    if (!mic_start((int)secs, (int)rate)) {
        out_msg("The microphone check already runs. Type stop first.");
    }
}

static void cmd_tcp(int argc, char **argv)
{
    static const char *const keys[] = {"host", "port", "secs", NULL};
    if (!check_keys(argc, argv, keys)) {
        return;
    }
    const char *host = args_get(argc, argv, 1, "host");
    long port = 5001, secs = 10;
    if (!host) {
        out_msg("tcp host=<the deck's address> [port=5001] [secs=10]");
        return;
    }
    if (!opt_int(argc, argv, "port", 1, 65535, &port) || !opt_int(argc, argv, "secs", 1, 120, &secs)) {
        return;
    }
    if (!net_connected()) {
        out_msg("Wi-Fi is not connected.");
        return;
    }
    if (!netperf_tcp_start(host, (int)port, (int)secs)) {
        out_msg("Not started: an IPv4 address is needed, and only one tcp test at a time.");
    }
}

static void cmd_stats(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "off") == 0) {
        si_stats_every(0);
        return;
    }
    static const char *const keys[] = {"every", NULL};
    long every = DEF_REPORT_S;
    if (!check_keys(argc, argv, keys) || !opt_int(argc, argv, "every", 1, 3600, &every)) {
        return;
    }
    si_stats_every((int)every);
}


static void cmd_sd(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "info") == 0) {
        sd_emit_info();
        return;
    }
    if (strcmp(argv[1], "mount") == 0) {
        static const char *const keys[] = {"khz", "mode", NULL};
        const char *bad = NULL;
        if (!args_check_keys(argc, argv, 2, keys, &bad)) {
            bad_option(bad);
            return;
        }
        long khz = 20000;
        const char *v = args_get(argc, argv, 2, "khz");
        if (v && !args_int(v, 400, 40000, &khz)) {
            out_msg("khz: 400 to 40000");
            return;
        }
        const char *mode = args_get(argc, argv, 2, "mode");
        if (mode && strcmp(mode, "spi") != 0 && strcmp(mode, "sdmmc") != 0) {
            out_msg("mode: spi or sdmmc");
            return;
        }
        sd_mount_mode((int)khz, mode && strcmp(mode, "sdmmc") == 0);
    } else if (strcmp(argv[1], "umount") == 0 || strcmp(argv[1], "unmount") == 0) {
        sd_unmount();
    } else if (strcmp(argv[1], "ls") == 0) {
        sd_list(argc >= 3 && strcmp(argv[2], "/") == 0);
    } else {
        bad_option(argv[1]);
    }
}

static void cmd_sdbench(int argc, char **argv)
{
    static const char *const keys[] = {"mib", "bs", "src", "read", NULL};
    if (!check_keys(argc, argv, keys)) {
        return;
    }
    sdbench_args_t a = {.mib = 8, .n_bs = 4, .src_int = true, .src_psram = false, .read = true};
    a.bs[0] = 4096;
    a.bs[1] = 16384;
    a.bs[2] = 32768;
    a.bs[3] = 65536;
    long v = a.mib;
    if (!opt_int(argc, argv, "mib", 1, 1024, &v)) {
        return;
    }
    a.mib = (int)v;
    v = 1;
    if (!opt_int(argc, argv, "read", 0, 1, &v)) {
        return;
    }
    a.read = v != 0;
    const char *s;
    if ((s = args_get(argc, argv, 1, "bs")) && (a.n_bs = args_int_list(s, 512, 262144, a.bs, 8)) < 0) {
        out_msg("bs: bytes per call, 512 to 262144, e.g. bs=4096,32768");
        return;
    }
    if ((s = args_get(argc, argv, 1, "src"))) {
        a.src_int = strcmp(s, "int") == 0 || strcmp(s, "both") == 0;
        a.src_psram = strcmp(s, "psram") == 0 || strcmp(s, "both") == 0;
        if (!a.src_int && !a.src_psram) {
            out_msg("src: int, psram or both");
            return;
        }
    }
    if (!sd_bench_start(&a)) {
        out_msg("Not started: mount the card first, and only one card job (no recording) at a time.");
    }
}

static void cmd_rec(int argc, char **argv)
{
    static const char *const keys[] = {"secs", "size", "q", "xclk", "fb", "fps", "mic", "rate",
                                       "bs", "ring", "sync", "wsrc", NULL};
    if (!check_keys(argc, argv, keys)) {
        return;
    }
    rec_args_t a = {.secs = 300, .size = f0_size_find("HD"), .q = DEF_QUALITY, .xclk = DEF_XCLK_MHZ,
                    .fb = DEF_FB_COUNT, .fps = 0, .mic = 1, .rate = DEF_MIC_RATE, .bs = 32768,
                    .ring_kb = 2048, .sync_s = 5, .wsrc_int = true};
    struct {
        const char *key;
        long min, max;
        int *dst;
    } ints[] = {
        {"secs", 0, 14400, &a.secs}, {"q", 0, 63, &a.q},       {"xclk", 5, 40, &a.xclk},
        {"fb", 1, 3, &a.fb},         {"fps", 0, 60, &a.fps},   {"mic", 0, 1, &a.mic},
        {"rate", 8000, 48000, &a.rate}, {"bs", 512, 262144, &a.bs}, {"ring", 64, 6144, &a.ring_kb},
        {"sync", 0, 600, &a.sync_s},
    };
    for (size_t i = 0; i < sizeof(ints) / sizeof(ints[0]); i++) {
        long v = *ints[i].dst;
        if (!opt_int(argc, argv, ints[i].key, ints[i].min, ints[i].max, &v)) {
            return;
        }
        *ints[i].dst = (int)v;
    }
    const char *s = args_get(argc, argv, 1, "size");
    if (s && (a.size = f0_size_find(s)) < 0) {
        out_msg("size: QVGA VGA SVGA XGA HD SXGA UXGA FHD QXGA");
        return;
    }
    if ((s = args_get(argc, argv, 1, "wsrc"))) {
        if (strcmp(s, "int") != 0 && strcmp(s, "psram") != 0) {
            out_msg("wsrc: int or psram");
            return;
        }
        a.wsrc_int = strcmp(s, "int") == 0;
    }
    rec_start(&a);
}

static void cmd_sdsum(int argc, char **argv)
{
    if (argc != 2) {
        out_msg("sdsum <file in /" SD_PROBE_DIR "/>");
        return;
    }
    if (!sd_sum_start(argv[1])) {
        out_msg("Not started: mount the card, give a probe file (not the one being recorded), one job at a time.");
    }
}

static void cmd_sdrm(int argc, char **argv)
{
    if (argc != 2) {
        out_msg("sdrm <file in /" SD_PROBE_DIR "/> | sdrm all");
        return;
    }
    int n = sd_rm(argv[1]);
    out_msg("Deleted %d file(s).", n);
}

static void run_line(char *line)
{
    char *argv[ARGS_MAX];
    int argc = args_split(line, argv, ARGS_MAX);
    if (argc == 0) {
        return;
    }
    const char *c = argv[0];
    if (strcmp(c, "help") == 0 || strcmp(c, "?") == 0) {
        help();
    } else if (strcmp(c, "info") == 0) {
        info();
    } else if (strcmp(c, "mem") == 0) {
        si_emit_mem("cmd");
    } else if (strcmp(c, "wifi") == 0) {
        cmd_wifi(argc, argv);
    } else if (strcmp(c, "sweep") == 0) {
        cmd_sweep(argc, argv);
    } else if (strcmp(c, "soak") == 0) {
        cmd_soak(argc, argv);
    } else if (strcmp(c, "mic") == 0) {
        cmd_mic(argc, argv);
    } else if (strcmp(c, "tcp") == 0) {
        cmd_tcp(argc, argv);
    } else if (strcmp(c, "stats") == 0) {
        cmd_stats(argc, argv);
    } else if (strcmp(c, "sd") == 0) {
        cmd_sd(argc, argv);
    } else if (strcmp(c, "sdbench") == 0) {
        cmd_sdbench(argc, argv);
    } else if (strcmp(c, "rec") == 0) {
        cmd_rec(argc, argv);
    } else if (strcmp(c, "sdsum") == 0) {
        cmd_sdsum(argc, argv);
    } else if (strcmp(c, "sdrm") == 0) {
        cmd_sdrm(argc, argv);
    } else if (strcmp(c, "stop") == 0) {
        probe_stop();
        rec_stop();
        sd_stop();
        mic_stop();
        netperf_stop();
        http_stop_all();
        out_msg("Stopping what runs.");
    } else if (strcmp(c, "reboot") == 0) {
        out_msg("Restarting.");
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
