// Host tests for the pure code in src/core (no ESP-IDF needed).
// Run: python tools/run_native_tests.py

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "args.h"
#include "lineedit.h"
#include "netrules.h"
#include "report.h"
#include "stats.h"

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                              \
    do {                                                                         \
        g_checks++;                                                              \
        if (!(cond)) {                                                           \
            g_failures++;                                                        \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
        }                                                                        \
    } while (0)

#define CHECK_STR(a, b) CHECK(strcmp((a), (b)) == 0)
#define CHECK_NEAR(a, b, tol) CHECK(fabs((double)(a) - (double)(b)) <= (tol))

// Feeds a whole string; collects the echo; returns the last result.
static le_result_t feed(lineedit_t *le, const char *s, char *echo_all, size_t cap)
{
    le_result_t last = LE_NONE;
    size_t used = 0;
    echo_all[0] = '\0';
    for (const char *p = s; *p; p++) {
        char echo[LE_ECHO_MAX];
        size_t n = 0;
        le_result_t r = le_feed(le, (uint8_t)*p, echo, &n);
        if (used + n < cap) {
            memcpy(echo_all + used, echo, n);
            used += n;
            echo_all[used] = '\0';
        }
        if (r != LE_NONE) {
            last = r;
        }
    }
    return last;
}

static void test_lineedit(void)
{
    lineedit_t le;
    char echo[512];

    le_init(&le);
    CHECK(feed(&le, "info\r", echo, sizeof(echo)) == LE_LINE);
    CHECK_STR(le.buf, "info");
    CHECK_STR(echo, "info\r\n");

    // CR LF is one line end; the LF does not make an empty second line.
    le_init(&le);
    CHECK(feed(&le, "mem\r\n", echo, sizeof(echo)) == LE_LINE);
    CHECK_STR(le.buf, "mem");
    CHECK(feed(&le, "x", echo, sizeof(echo)) == LE_NONE);
    CHECK_STR(le.buf, "x");

    // LF alone ends a line too.
    le_init(&le);
    CHECK(feed(&le, "help\n", echo, sizeof(echo)) == LE_LINE);
    CHECK_STR(le.buf, "help");

    // Backspace and DEL erase, with the terminal's erase sequence.
    le_init(&le);
    CHECK(feed(&le, "sweeq\x7fp\r", echo, sizeof(echo)) == LE_LINE);
    CHECK_STR(le.buf, "sweep");
    CHECK_STR(echo, "sweeq\b \bp\r\n");
    le_init(&le);
    CHECK(feed(&le, "\x08\x08ok\r", echo, sizeof(echo)) == LE_LINE);
    CHECK_STR(le.buf, "ok");

    // Secret mode: nothing typed is echoed, not even backspaces; only the line end.
    le_init(&le);
    le_set_secret(&le, true);
    CHECK(feed(&le, "hunter22x\x7f\r\n", echo, sizeof(echo)) == LE_LINE);
    CHECK_STR(le.buf, "hunter22");
    CHECK_STR(echo, "\r\n");
    CHECK(strstr(echo, "hunter") == NULL);

    // Ctrl-C cancels and clears.
    le_init(&le);
    CHECK(feed(&le, "abc\x03", echo, sizeof(echo)) == LE_CANCEL);
    CHECK(le.len == 0);
    CHECK_STR(echo, "abc^C\r\n");

    // Arrow keys (ESC [ A) are dropped whole.
    le_init(&le);
    CHECK(feed(&le, "a\x1b[Ab\x1b[1;5Cc\r", echo, sizeof(echo)) == LE_LINE);
    CHECK_STR(le.buf, "abc");

    // Overflow: the line is cut at LE_MAX and flagged.
    le_init(&le);
    char longline[LE_MAX + 20];
    memset(longline, 'z', sizeof(longline) - 2);
    longline[sizeof(longline) - 2] = '\r';
    longline[sizeof(longline) - 1] = '\0';
    CHECK(feed(&le, longline, echo, sizeof(echo)) == LE_LINE);
    CHECK(le.len == LE_MAX);
    CHECK(le.overflow);
    // ... and the next line starts clean.
    CHECK(feed(&le, "ok\r", echo, sizeof(echo)) == LE_LINE);
    CHECK_STR(le.buf, "ok");
    CHECK(!le.overflow);

    // UTF-8 bytes are kept (a network name may hold them).
    le_init(&le);
    CHECK(feed(&le, "caf\xc3\xa9\r", echo, sizeof(echo)) == LE_LINE);
    CHECK_STR(le.buf, "caf\xc3\xa9");
}

static void test_args(void)
{
    char line[] = "  sweep xclk=16,20\tsizes=VGA,hd q=12  secs=5 ";
    char *argv[ARGS_MAX];
    int argc = args_split(line, argv, ARGS_MAX);
    CHECK(argc == 5);
    CHECK_STR(argv[0], "sweep");
    CHECK_STR(args_get(argc, argv, 1, "q"), "12");
    CHECK_STR(args_get(argc, argv, 1, "sizes"), "VGA,hd");
    CHECK(args_get(argc, argv, 1, "size") == NULL);   // a prefix is not a key
    CHECK(args_get(argc, argv, 1, "sweep") == NULL);

    static const char *const keys[] = {"xclk", "sizes", "q", "secs", NULL};
    const char *bad = NULL;
    CHECK(args_check_keys(argc, argv, 1, keys, &bad));
    char line2[] = "sweep secs=5 bogus=1";
    argc = args_split(line2, argv, ARGS_MAX);
    CHECK(!args_check_keys(argc, argv, 1, keys, &bad));
    CHECK_STR(bad, "bogus=1");
    char line3[] = "sweep fast";
    argc = args_split(line3, argv, ARGS_MAX);
    CHECK(!args_check_keys(argc, argv, 1, keys, &bad));
    CHECK_STR(bad, "fast");

    long v = 0;
    CHECK(args_int("42", 0, 63, &v) && v == 42);
    CHECK(!args_int("64", 0, 63, &v));
    CHECK(!args_int("-1", 0, 63, &v));
    CHECK(!args_int("12x", 0, 63, &v));
    CHECK(!args_int("", 0, 63, &v));
    CHECK(!args_int(NULL, 0, 63, &v));

    long list[4];
    CHECK(args_int_list("10,12,15", 0, 63, list, 4) == 3);
    CHECK(list[0] == 10 && list[1] == 12 && list[2] == 15);
    CHECK(args_int_list("10,,15", 0, 63, list, 4) == -1);
    CHECK(args_int_list("10,", 0, 63, list, 4) == -1);
    CHECK(args_int_list("1,2,3,4,5", 0, 63, list, 4) == -1);
    CHECK(args_int_list("99", 0, 63, list, 4) == -1);

    CHECK(f0_size_find("HD") == 4);
    CHECK(f0_size_find("hd") == 4);
    CHECK(f0_size_find("1280x720") == 4);
    CHECK(f0_size_find("2048x1536") == F0_SIZE_COUNT - 1);
    CHECK(f0_size_find("1280x721") == -1);
    CHECK(f0_size_find("1280x720p") == -1);
    CHECK(f0_size_find("4K") == -1);
    CHECK(F0_SIZE_COUNT == 9);
    CHECK_STR(F0_SIZES[F0_SIZE_COUNT - 1].name, "QXGA");

    int sizes[12];
    CHECK(f0_size_list("all", sizes, 12) == F0_SIZE_COUNT);
    CHECK(f0_size_list("VGA,1280x720,QXGA", sizes, 12) == 3);
    CHECK(sizes[0] == 1 && sizes[1] == 4 && sizes[2] == 8);
    CHECK(f0_size_list("VGA,NOPE", sizes, 12) == -1);
}

static void test_report(void)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "fps");
    rep_str(&r, "size", "HD");
    rep_int(&r, "q", 12);
    rep_fix(&r, "fps", 14.987, 2);
    rep_fix(&r, "temp", NAN, 1);
    rep_str(&r, "note", "two words=bad");
    rep_str(&r, "empty", "");
    CHECK_STR(rep_line(&r), "F0 fps size=HD q=12 fps=14.99 temp=- note=two_words_bad empty=-");
    CHECK(!r.truncated);

    // A too-small buffer keeps whole fields only.
    char small[24];
    rep_begin(&r, small, sizeof(small), "mem");
    rep_int(&r, "heap_int", 123456);
    rep_int(&r, "psram", 7000);
    CHECK(r.truncated);
    CHECK_STR(rep_line(&r), "F0 mem heap_int=123456");
}

static void test_stats(void)
{
    acc_t a;
    acc_reset(&a);
    CHECK(acc_avg(&a) == 0.0);
    acc_add(&a, 10);
    acc_add(&a, 20);
    acc_add(&a, 30);
    CHECK(a.n == 3 && a.min == 10 && a.max == 30);
    CHECK_NEAR(acc_avg(&a), 20.0, 1e-9);
    CHECK_NEAR(acc_sd(&a), sqrt(200.0 / 3.0), 1e-9);

    // A full-scale sine reads -3.0 dBFS; DC is removed from the RMS.
    static int16_t s[16000];
    for (int i = 0; i < 16000; i++) {
        s[i] = (int16_t)lrint(32767.0 * sin(2 * M_PI * 1000.0 * i / 16000.0));
    }
    mic_acc_t m;
    mic_acc_reset(&m);
    mic_acc_add(&m, s, 16000);
    CHECK_NEAR(mic_rms_dbfs(&m), -3.01, 0.02);
    CHECK_NEAR(mic_peak_dbfs(&m), 0.0, 0.01);
    CHECK_NEAR(mic_dc(&m), 0.0, 0.5);
    CHECK(m.clipped > 0);   // the peaks sit at 32767

    // A quiet sine (-40 dBFS peak) on a DC offset of -300.
    for (int i = 0; i < 16000; i++) {
        s[i] = (int16_t)lrint(-300.0 + 327.68 * sin(2 * M_PI * 440.0 * i / 16000.0));
    }
    mic_acc_reset(&m);
    mic_acc_add(&m, s, 16000);
    CHECK_NEAR(mic_dc(&m), -300.0, 0.5);
    CHECK_NEAR(mic_rms_dbfs(&m), -43.01, 0.1);
    CHECK(m.clipped == 0);

    // Silence and no samples read as the floor.
    memset(s, 0, sizeof(s));
    mic_acc_reset(&m);
    CHECK(mic_rms_dbfs(&m) == -120.0);
    mic_acc_add(&m, s, 100);
    CHECK(mic_rms_dbfs(&m) == -120.0);
    CHECK(mic_peak_dbfs(&m) == -120.0);

    // JPEG framing.
    uint8_t jpg[64] = {0xFF, 0xD8, 0xFF, 0xE0};
    jpg[40] = 0xFF;
    jpg[41] = 0xD9;   // EOI, then padding
    CHECK(jpeg_looks_whole(jpg, 50));
    CHECK(!jpeg_looks_whole(jpg, 64));   // EOI not in the last 16 bytes
    jpg[0] = 0x00;
    CHECK(!jpeg_looks_whole(jpg, 50));
    uint8_t tiny[4] = {0xFF, 0xD8, 0xFF, 0xD9};
    CHECK(jpeg_looks_whole(tiny, 4));
    CHECK(!jpeg_looks_whole(tiny, 3));
    CHECK(!jpeg_looks_whole(NULL, 10));
}

static void test_netrules(void)
{
#define IP(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))
    CHECK(ipv4_is_private(IP(192, 168, 68, 174)));
    CHECK(ipv4_is_private(IP(10, 44, 0, 2)));
    CHECK(ipv4_is_private(IP(172, 16, 0, 1)));
    CHECK(ipv4_is_private(IP(172, 31, 255, 255)));
    CHECK(!ipv4_is_private(IP(172, 32, 0, 1)));
    CHECK(!ipv4_is_private(IP(172, 15, 0, 1)));
    CHECK(ipv4_is_private(IP(169, 254, 1, 1)));
    CHECK(ipv4_is_private(IP(127, 0, 0, 1)));
    CHECK(!ipv4_is_private(IP(8, 8, 8, 8)));
    CHECK(!ipv4_is_private(IP(192, 169, 0, 1)));
    CHECK(!ipv4_is_private(IP(100, 64, 0, 1)));   // carrier-grade NAT is not the LAN

    CHECK(token_equal("abc123", "abc123"));
    CHECK(!token_equal("abc124", "abc123"));
    CHECK(!token_equal("abc12", "abc123"));
    CHECK(!token_equal("abc1234", "abc123"));
    CHECK(!token_equal("", "abc123"));
    CHECK(!token_equal("", ""));        // an unset token never matches
    CHECK(!token_equal(NULL, "abc"));
    CHECK(!token_equal("abc", NULL));

    uint8_t raw[3] = {0x00, 0xab, 0xff};
    char hex[7];
    hex_encode(raw, 3, hex);
    CHECK_STR(hex, "00abff");
}

int main(void)
{
    test_lineedit();
    test_args();
    test_report();
    test_stats();
    test_netrules();
    printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
