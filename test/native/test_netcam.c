// Host tests for the camera firmware's pure code: the /av records, the audio
// clock, JSON writing and reading, the controls list, the policies and the
// network rules. Run: python tools/run_native_tests.py

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aclock.h"
#include "avproto.h"
#include "controls.h"
#include "jsonr.h"
#include "jsonw.h"
#include "netrules.h"
#include "policy.h"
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

#define CHECK_STR(a, b) CHECK((a) && strcmp((a), (b)) == 0)

static void test_avproto(void)
{
    uint8_t h[AV_HDR_LEN];
    av_hdr_encode(h, AV_PCM, AV_FLAG_LOST, 1032, 7, 0x0102030405060708ULL);
    CHECK(memcmp(h, "VHS1", 4) == 0);
    CHECK(h[4] == AV_PCM);
    CHECK(h[5] == AV_FLAG_LOST);
    CHECK(h[6] == 24 && h[7] == 0);                       // header length, little-endian
    CHECK(h[8] == 0x08 && h[9] == 0x04 && h[10] == 0 && h[11] == 0);   // 1032
    CHECK(h[12] == 7 && h[13] == 0);
    CHECK(h[16] == 0x08 && h[23] == 0x01);                // u64 little-endian

    av_hdr_t d;
    CHECK(av_hdr_decode(h, sizeof(h), &d) == 1);
    CHECK(d.type == AV_PCM && d.flags == AV_FLAG_LOST && d.hdr_len == 24);
    CHECK(d.len == 1032 && d.seq == 7 && d.t_us == 0x0102030405060708ULL);

    // Split reads: a partial header asks for more; a wrong first byte fails at once.
    CHECK(av_hdr_decode(h, 3, &d) == 0);
    CHECK(av_hdr_decode(h, 23, &d) == 0);
    uint8_t junk[AV_HDR_LEN];
    memcpy(junk, h, sizeof(junk));
    junk[0] = 'X';
    CHECK(av_hdr_decode(junk, 1, &d) == -1);
    CHECK(av_hdr_decode(junk, sizeof(junk), &d) == -1);

    // A longer header is accepted (readers skip the extra bytes); a shorter one is not.
    memcpy(junk, h, sizeof(junk));
    junk[6] = 32;
    CHECK(av_hdr_decode(junk, sizeof(junk), &d) == 1 && d.hdr_len == 32);
    junk[6] = 20;
    CHECK(av_hdr_decode(junk, sizeof(junk), &d) == -1);
    // An absurd payload length is garbage.
    av_hdr_encode(junk, AV_JPEG, 0, AV_MAX_PAYLOAD + 1, 0, 0);
    CHECK(av_hdr_decode(junk, sizeof(junk), &d) == -1);

    av_seq_t s;
    av_seq_init(&s);
    CHECK(av_seq_take(&s, AV_JPEG) == 0);
    CHECK(av_seq_take(&s, AV_JPEG) == 1);
    CHECK(av_seq_take(&s, AV_PCM) == 0);
    CHECK(av_seq_take(&s, AV_JPEG) == 2);
    CHECK(av_seq_take(&s, 99) == 0);

    uint8_t b[8];
    av_put_u64(b, 123456789012345ULL);
    CHECK(av_get_u64(b) == 123456789012345ULL);
}

static void test_aclock(void)
{
    aclock_t ac;
    ac_init(&ac, 16000);
    // True base 1,000,000 us; 512-sample reads (32 ms) returning 0-5 ms late.
    const int64_t base = 1000000;
    const int lat[] = {3000, 1000, 4000, 200, 2500, 5000, 800, 300, 4100, 1500};
    uint64_t pos = 0;
    for (int i = 0; i < 200; i++) {
        pos += 512;
        int64_t arrived = base + (int64_t)(pos * 1000000 / 16000);
        ac_update(&ac, arrived + lat[i % 10], pos);
    }
    // The base follows the least-delayed read (200 us late), give or take the creep.
    CHECK(llabs(ac.base_us - (base + 200)) < 250);
    CHECK(llabs(ac_time_of(&ac, 16000) - (base + 1000000 + 200)) < 250);

    // Lost samples that were counted keep the base.
    pos += 240 * 3;   // three DMA buffers lost, counted
    pos += 512;
    ac_update(&ac, base + (int64_t)(pos * 1000000 / 16000) + 300, pos);
    CHECK(llabs(ac.base_us - (base + 200)) < 300);

    // Uncounted loss of 100 ms: every candidate is 100 ms late; after the
    // jump guard's reads the base moves to the new line.
    uint64_t uncounted = 1600;
    for (int i = 0; i < 20; i++) {
        pos += 512;
        int64_t arrived = base + (int64_t)((pos + uncounted) * 1000000 / 16000);
        ac_update(&ac, arrived + 500 + i * 10, pos);
    }
    CHECK(llabs(ac.base_us - (base + 100000 + 500)) < 1000);

    // A read that returns early (a new, smaller delay) lowers the base at once.
    pos += 512;
    ac_update(&ac, base + 100000 + (int64_t)(pos * 1000000 / 16000) + 50, pos);
    CHECK(llabs(ac.base_us - (base + 100000 + 50)) < 5);
}

static void test_jsonw(void)
{
    char buf[256];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));
    jw_obj(&w, NULL);
    jw_str(&w, "name", "Cam \"1\"\\\n");
    jw_int(&w, "n", -42);
    jw_num(&w, "t", 41.26, 1);
    jw_num(&w, "z", -0.04, 1);
    jw_num(&w, "nan", NAN, 1);
    jw_bool(&w, "ok", true);
    jw_null(&w, "x");
    jw_arr(&w, "list");
    jw_int(&w, NULL, 1);
    jw_str(&w, NULL, "\x01");
    jw_obj(&w, NULL);
    jw_obj_end(&w);
    jw_arr_end(&w);
    jw_str(&w, "cjk", "\xe6\x97\xa5\xe6\x9c\xac");
    jw_obj_end(&w);
    CHECK_STR(jw_done(&w), "{\"name\":\"Cam \\\"1\\\"\\\\\\n\",\"n\":-42,\"t\":41.3,\"z\":0.0,\"nan\":null,"
                           "\"ok\":true,\"x\":null,\"list\":[1,\"\\u0001\",{}],\"cjk\":\"\xe6\x97\xa5\xe6\x9c\xac\"}");

    // Overflow: NULL, never a cut text.
    char small[10];
    jw_init(&w, small, sizeof(small));
    jw_obj(&w, NULL);
    jw_str(&w, "key", "a long value");
    jw_obj_end(&w);
    CHECK(jw_done(&w) == NULL);

    // An unclosed object is not done.
    jw_init(&w, buf, sizeof(buf));
    jw_obj(&w, NULL);
    CHECK(jw_done(&w) == NULL);
}

static void test_jsonr(void)
{
    jr_pair_t p[8];
    const char *err = NULL;
    const char *t = " { \"brightness\" : -2, \"vflip\":true, \"name\":\"Gar\\u00e9 \\\"x\\\"\", \"n\":null } ";
    int n = jr_parse_flat(t, strlen(t), p, 8, &err);
    CHECK(n == 4);
    CHECK_STR(p[0].key, "brightness");
    CHECK(p[0].kind == JR_NUM && p[0].num == -2);
    CHECK(p[1].kind == JR_BOOL && p[1].num == 1);
    CHECK(p[2].kind == JR_STR);
    CHECK_STR(p[2].str, "Gar\xc3\xa9 \"x\"");
    CHECK(p[3].kind == JR_NULL);

    CHECK(jr_parse_flat("{}", 2, p, 8, &err) == 0);
    // Not NUL-terminated: only len bytes are read.
    CHECK(jr_parse_flat("{\"a\":1}garbage", 7, p, 8, &err) == 1);

    const char *bad[] = {
        "", "[]", "{\"a\":{}}", "{\"a\":[1]}", "{\"a\":1.5}", "{\"a\":1e3}", "{\"a\":1,}", "{\"a\" 1}",
        "{\"a\":1} x", "{a:1}", "{\"a\":\"\x01\"}", "{\"a\":-}", "{\"a\":\"open", "{\"a\":99999999999999999999}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        err = NULL;
        int r = jr_parse_flat(bad[i], strlen(bad[i]), p, 8, &err);
        CHECK(r == -1);
        CHECK(err != NULL);
    }
    // Too many keys for the room given.
    CHECK(jr_parse_flat("{\"a\":1,\"b\":2,\"c\":3}", 19, p, 2, &err) == -1);
    // Too long a string.
    char longv[200];
    snprintf(longv, sizeof(longv), "{\"a\":\"%0100d\"}", 0);
    CHECK(jr_parse_flat(longv, strlen(longv), p, 8, &err) == -1);
}

static void test_controls(void)
{
    CHECK(ctl_sensor_kind("OV3660") == SENSOR_OV3660);
    CHECK(ctl_sensor_kind("ov2640") == SENSOR_OV2640);
    CHECK(ctl_sensor_kind("GC0308") == SENSOR_OTHER);
    CHECK(ctl_sensor_kind(NULL) == SENSOR_OTHER);

    CHECK(ctl_find("brightness") == CTL_BRIGHTNESS);
    CHECK(ctl_find("vflip") == CTL_VFLIP);
    CHECK(ctl_find("nope") == -1);

    ctl_desc_t d = ctl_desc(SENSOR_OV3660, CTL_SATURATION);
    CHECK(d.min == -4 && d.max == 4 && d.present);
    CHECK(ctl_valid(&d, -4) && ctl_valid(&d, 4) && !ctl_valid(&d, 5));
    d = ctl_desc(SENSOR_OV2640, CTL_BRIGHTNESS);
    CHECK(d.min == -2 && d.max == 2);
    d = ctl_desc(SENSOR_OV2640, CTL_SHARPNESS);
    CHECK(!d.present && !ctl_valid(&d, 0));
    d = ctl_desc(SENSOR_OV3660, CTL_AGC_GAIN);
    CHECK(d.max == 64);
    d = ctl_desc(SENSOR_OTHER, CTL_BRIGHTNESS);
    CHECK(!d.present);
    d = ctl_desc(SENSOR_OTHER, CTL_VFLIP);
    CHECK(d.present);

    static char buf[8192];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));
    int values[CTL_COUNT] = {0};
    values[CTL_VFLIP] = 1;
    jw_obj(&w, NULL);
    ctl_json(&w, "controls", SENSOR_OV3660, values, 1500);
    jw_obj_end(&w);
    const char *j = jw_done(&w);
    CHECK(j != NULL);
    CHECK(j && strstr(j, "{\"id\":\"vflip\",\"name\":\"Flip\",\"kind\":\"switch\",\"min\":0,\"max\":1,"
                         "\"step\":1,\"default\":0,\"value\":1}") != NULL);
    CHECK(j && strstr(j, "\"id\":\"aec_value\",\"name\":\"Exposure\",\"kind\":\"number\",\"min\":0,\"max\":1500") != NULL);
    CHECK(j && strstr(j, "\"menu\":[\"Auto\",\"Sunny\",\"Cloudy\",\"Office\",\"Home\"]") != NULL);
    // The result parses as JSON in the Python tests; here: balanced brackets.
    int depth = 0;
    for (const char *p = j; p && *p; p++) {
        depth += (*p == '{' || *p == '[') - (*p == '}' || *p == ']');
    }
    CHECK(depth == 0);
}

static void test_rategate(void)
{
    rategate_t g;
    // XGA's 27.8 fps (36 ms) under a 20 fps cap: about 20 fps on average.
    rg_init(&g, 20);
    int passed = 0;
    for (int i = 0; i < 1000; i++) {
        passed += rg_accept(&g, (int64_t)i * 36000);
    }
    double fps = passed / (1000 * 0.036);
    CHECK(fps > 19.0 && fps <= 20.2);

    // HD's 17.4 fps under a 20 fps cap: every frame.
    rg_init(&g, 20);
    passed = 0;
    for (int i = 0; i < 100; i++) {
        passed += rg_accept(&g, (int64_t)i * 57400);
    }
    CHECK(passed == 100);

    // Timestamp jitter of a millisecond does not drop frames that are on time.
    rg_init(&g, 10);
    passed = 0;
    for (int i = 0; i < 100; i++) {
        passed += rg_accept(&g, (int64_t)i * 100000 + ((i % 2) ? -1000 : 1000));
    }
    CHECK(passed == 100);

    // After a 2 s gap, no burst: the next frames are spaced again.
    rg_init(&g, 10);
    CHECK(rg_accept(&g, 0));
    CHECK(rg_accept(&g, 2000000));
    CHECK(!rg_accept(&g, 2036000));
    CHECK(!rg_accept(&g, 2072000));
    CHECK(rg_accept(&g, 2108000));

    // No cap: everything passes.
    rg_init(&g, 0);
    CHECK(rg_accept(&g, 0) && rg_accept(&g, 1) && rg_accept(&g, 2));
    // Halving the cap keeps working (the thermal guard).
    rg_init(&g, 20);
    rg_set_fps(&g, 10);
    passed = 0;
    for (int i = 0; i < 1000; i++) {
        passed += rg_accept(&g, (int64_t)i * 36000);
    }
    fps = passed / (1000 * 0.036);
    CHECK(fps > 9.3 && fps <= 10.2);
}

static void test_thermal(void)
{
    thermal_t t;
    th_init(&t, 65.0f, 70.0f, 60.0f, 3.0f);
    CHECK(th_update(&t, 50.0f) == TH_OK);
    CHECK(th_update(&t, NAN) == TH_OK);
    CHECK(th_update(&t, 65.0f) == TH_THROTTLE);
    CHECK(th_update(&t, 63.0f) == TH_THROTTLE);    // hysteresis: still above 62
    CHECK(th_update(&t, 61.9f) == TH_OK);
    CHECK(th_update(&t, 71.0f) == TH_PAUSE);       // straight to pause
    CHECK(th_update(&t, 66.0f) == TH_PAUSE);       // stays paused until below 60
    CHECK(th_update(&t, NAN) == TH_PAUSE);
    CHECK(th_update(&t, 59.9f) == TH_OK);          // below 62 too: all clear
    th_init(&t, 65.0f, 70.0f, 64.0f, 3.0f);
    CHECK(th_update(&t, 70.0f) == TH_PAUSE);
    CHECK(th_update(&t, 63.5f) == TH_THROTTLE);    // below resume but above 62
    CHECK_STR(th_name(TH_THROTTLE), "throttled");
    CHECK_STR(th_name(TH_PAUSE), "paused");
    CHECK_STR(th_name(TH_OK), "ok");
}

static void test_pairwin(void)
{
    pairwin_t p;
    pw_init(&p, 3000, 60000);
    uint32_t t = 0xfffff000u;   // across the 32-bit wrap
    CHECK(!pw_button(&p, t, true));
    CHECK(!pw_button(&p, t + 2999, true));
    CHECK(!pw_is_open(&p, t + 2999));
    CHECK(pw_button(&p, t + 3000, true));       // opens once
    CHECK(!pw_button(&p, t + 5000, true));      // still held: no second opening
    CHECK(pw_is_open(&p, t + 5000));
    CHECK(pw_remaining_ms(&p, t + 5000) == 58000);
    CHECK(pw_take(&p, t + 6000));               // the token, once
    CHECK(!pw_take(&p, t + 6001));
    CHECK(!pw_is_open(&p, t + 6001));

    // A short press does nothing; release resets the hold.
    pw_init(&p, 3000, 60000);
    pw_button(&p, 0, true);
    pw_button(&p, 2000, false);
    pw_button(&p, 2100, true);
    CHECK(!pw_button(&p, 4000, true));
    CHECK(pw_button(&p, 5100, true));

    // The window closes by itself.
    pw_init(&p, 3000, 60000);
    pw_open(&p, 100);
    CHECK(pw_is_open(&p, 60099));
    CHECK(!pw_is_open(&p, 60100));
    CHECK(!pw_take(&p, 60100));
    CHECK(pw_remaining_ms(&p, 60100) == 0);
}

static void test_led(void)
{
    CHECK(led_choose(true, true, true, false) == LED_PAIRING);
    CHECK(led_choose(false, true, true, false) == LED_ON);
    CHECK(led_choose(false, false, true, false) == LED_JOINING);
    CHECK(led_choose(false, false, false, false) == LED_SLOW);
    CHECK(led_choose(false, false, false, true) == LED_OFF);
    CHECK(led_level(LED_ON, 12345) && !led_level(LED_OFF, 12345));
    CHECK(led_level(LED_SLOW, 500) && !led_level(LED_SLOW, 1500));
    CHECK(led_level(LED_JOINING, 50) && !led_level(LED_JOINING, 500));
    CHECK(led_level(LED_PAIRING, 50) && !led_level(LED_PAIRING, 150) && led_level(LED_PAIRING, 250));
    CHECK_STR(led_name(LED_PAIRING), "pairing");
}

static void test_wifi_rules(void)
{
    CHECK(!wifi_should_fallback(false, false, 29999, 30000));
    CHECK(wifi_should_fallback(false, false, 30000, 30000));
    CHECK(!wifi_should_fallback(false, true, 90000, 30000));   // was connected once: keeps trying
    CHECK(!wifi_should_fallback(true, false, 90000, 30000));   // already the camera's own network

    const char *stored[3] = {"home", "", "phone"};
    scan_seen_t seen[] = {{"neighbour", -30}, {"phone", -70}, {"home", -60}, {"home", -50}};
    CHECK(wifi_pick(stored, 3, seen, 4) == 0);
    scan_seen_t seen2[] = {{"phone", -80}, {"HOME", -40}};
    CHECK(wifi_pick(stored, 3, seen2, 2) == 2);    // names are case-sensitive
    CHECK(wifi_pick(stored, 3, seen2, 0) == -1);
    const char *none[3] = {NULL, "", NULL};
    CHECK(wifi_pick(none, 3, seen, 4) == -1);

    CHECK(name_ok("Garden"));
    CHECK(name_ok("\xe5\xba\xad\xe3\x81\xae\xe3\x82\xab\xe3\x83\xa1\xe3\x83\xa9"));   // CJK
    CHECK(name_ok("Caf\xc3\xa9 cam"));
    CHECK(!name_ok(""));
    CHECK(!name_ok(NULL));
    CHECK(!name_ok("012345678901234567890123456789012"));   // 33 bytes
    CHECK(name_ok("01234567890123456789012345678901"));     // 32 bytes
    CHECK(!name_ok("tab\there"));
    CHECK(!name_ok("bad\xc3"));            // cut sequence
    CHECK(!name_ok("\xc0\xaf"));           // overlong
    CHECK(!name_ok("\xed\xa0\x80"));       // surrogate
    CHECK(!name_ok("\xc2\x85"));           // C1 control
    CHECK(!name_ok("\xff"));

    uint32_t a;
    CHECK(ipv4_parse("10.44.0.1", &a) && a == ((10u << 24) | (44u << 16) | 1u));
    CHECK(ipv4_parse("192.168.1.57", &a));
    CHECK(!ipv4_parse("10.44.0", &a));
    CHECK(!ipv4_parse("10.44.0.1.", &a));
    CHECK(!ipv4_parse("10.44.0.256", &a));
    CHECK(!ipv4_parse("10.44.0.0001", &a));
    CHECK(!ipv4_parse("10.44..1", &a));
    CHECK(!ipv4_parse(" 10.44.0.1", &a));
    CHECK(!ipv4_parse(NULL, &a));
    ipv4_parse("10.44.0.1", &a);
    CHECK(ap_address_ok(a));
    ipv4_parse("10.44.0.0", &a);
    CHECK(!ap_address_ok(a));
    ipv4_parse("10.44.0.255", &a);
    CHECK(!ap_address_ok(a));
    ipv4_parse("8.8.8.1", &a);
    CHECK(!ap_address_ok(a));
    ipv4_parse("127.0.0.1", &a);
    CHECK(!ap_address_ok(a));
    ipv4_parse("169.254.0.1", &a);
    CHECK(!ap_address_ok(a));
    ipv4_parse("172.20.5.1", &a);
    CHECK(ap_address_ok(a));

    CHECK(token_format_ok("0123456789abcdef0123456789abcdef"));
    CHECK(!token_format_ok("0123456789ABCDEF0123456789abcdef"));
    CHECK(!token_format_ok("0123456789abcdef0123456789abcde"));
    CHECK(!token_format_ok(NULL));
}

static void test_jpeg_dims(void)
{
    // SOI, APP0 (len 16), DQT (len 4, shortened), SOF0 768 x 1024, then SOS.
    const uint8_t j[] = {0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0,
                         0xff, 0xdb, 0x00, 0x04, 0x00, 0x01,
                         0xff, 0xc0, 0x00, 0x11, 0x08, 0x03, 0x00, 0x04, 0x00, 0x03, 1, 0x21, 0, 2, 0x11, 1, 3, 0x11, 1,
                         0xff, 0xda, 0x00, 0x02};
    uint16_t w = 0, h = 0;
    CHECK(jpeg_dims(j, sizeof(j), &w, &h));
    CHECK(w == 1024 && h == 768);
    CHECK(!jpeg_dims(j, 30, &w, &h));          // cut before the frame header
    uint8_t bad[sizeof(j)];
    memcpy(bad, j, sizeof(j));
    bad[1] = 0xd9;                              // no SOI
    CHECK(!jpeg_dims(bad, sizeof(bad), &w, &h));
    memcpy(bad, j, sizeof(j));
    bad[20] = 0x00;                             // garbage where a marker belongs
    CHECK(!jpeg_dims(bad, sizeof(bad), &w, &h));
    CHECK(!jpeg_dims(NULL, 0, &w, &h));
}

int main(void)
{
    test_jpeg_dims();
    test_avproto();
    test_aclock();
    test_jsonw();
    test_jsonr();
    test_controls();
    test_rategate();
    test_thermal();
    test_pairwin();
    test_led();
    test_wifi_rules();
    printf("test_netcam: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
