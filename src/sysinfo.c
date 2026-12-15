#include "sysinfo.h"

#include <math.h>
#include <stdio.h>

#include "driver/temperature_sensor.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_mac.h"
#include "esp_psram.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "out.h"
#include "config.h"
#include "sdkconfig.h"

static temperature_sensor_handle_t s_tsens;
static char s_id[8];
static char s_short[6];
static char s_boot[10] = "00000000";
static bool s_marked;

void si_init(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_id, sizeof(s_id), "%02x%02x%02x", mac[3], mac[4], mac[5]);
    snprintf(s_short, sizeof(s_short), "%02x%02x", mac[4], mac[5]);
}

void si_temp_init(void)
{
    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
    if (temperature_sensor_install(&cfg, &s_tsens) == ESP_OK) {
        if (temperature_sensor_enable(s_tsens) != ESP_OK) {
            temperature_sensor_uninstall(s_tsens);
            s_tsens = NULL;
        }
    } else {
        s_tsens = NULL;
    }
}

const char *si_id(void)
{
    return s_id;
}

const char *si_short_id(void)
{
    return s_short;
}

const char *si_boot_id(void)
{
    return s_boot;
}

void si_new_boot_id(void)
{
    snprintf(s_boot, sizeof(s_boot), "%08lx", (unsigned long)esp_random());
}

void si_mem_mark(void)
{
    if (s_marked) {
        heap_caps_monitor_local_minimum_free_size_stop();
    }
    s_marked = heap_caps_monitor_local_minimum_free_size_start() == ESP_OK;
}

float si_temp_c(void)
{
    float t = NAN;
    if (!s_tsens || temperature_sensor_get_celsius(s_tsens, &t) != ESP_OK) {
        return NAN;
    }
    return t;
}

void si_rep_mem(rep_t *r)
{
    const uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    rep_int(r, "heap_int", (long long)(heap_caps_get_free_size(internal) / 1024));
    rep_int(r, "heap_int_min", (long long)(heap_caps_get_minimum_free_size(internal) / 1024));
    rep_int(r, "heap_int_big", (long long)(heap_caps_get_largest_free_block(internal) / 1024));
    rep_int(r, "psram", (long long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    rep_int(r, "psram_min", (long long)(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM) / 1024));
    rep_int(r, "psram_big", (long long)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
}

void si_rep_temp_up(rep_t *r)
{
    rep_fix(r, "temp", si_temp_c(), 1);
    rep_int(r, "up", (long long)(esp_timer_get_time() / 1000000));
}

void si_emit_mem(const char *tag)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "mem");
    rep_str(&r, "tag", tag);
    si_rep_mem(&r);
    out_emit(&r);
}

static const char *reset_name(esp_reset_reason_t why)
{
    switch (why) {
    case ESP_RST_POWERON: return "power_on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int_watchdog";
    case ESP_RST_TASK_WDT: return "task_watchdog";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep_sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_USB: return "usb";
    default: return "other";
    }
}

const char *si_reset_reason(void)
{
    return reset_name(esp_reset_reason());
}

void si_emit_boot(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    char rev[12];
    snprintf(rev, sizeof(rev), "%d.%d", chip.revision / 100, chip.revision % 100);

    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "boot");
    rep_str(&r, "fw", esp_app_get_description()->version);
    rep_int(&r, "proto", REPORT_PROTO);
    rep_str(&r, "idf", esp_get_idf_version());
    rep_str(&r, "chip", "esp32s3");
    rep_str(&r, "rev", rev);
    rep_int(&r, "cores", chip.cores);
    rep_int(&r, "cpu_mhz", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    rep_int(&r, "flash_mb", (long long)(flash / (1024 * 1024)));
    rep_int(&r, "psram_mb", (long long)(esp_psram_get_size() / (1024 * 1024)));
    rep_str(&r, "id", s_id);
    rep_str(&r, "reset", reset_name(esp_reset_reason()));
    si_rep_temp_up(&r);
    out_emit(&r);
}
