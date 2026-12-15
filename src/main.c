// vhs-netcam F0: a probe firmware for the Seeed XIAO ESP32S3 Sense.
//
// It measures what the network camera plan (report 066) left open: the
// sensor's JPEG frame rates per size, quality and XCLK; memory use; the chip
// temperature over time; Wi-Fi throughput (MJPEG over HTTP and raw TCP); and
// the PDM microphone. Results are "F0 <kind> key=value ..." lines on the USB
// serial console; tools/f0_table.py turns a captured log into tables.

#include "cli.h"
#include "esp_app_desc.h"
#include "led.h"
#include "net.h"
#include "nvs_flash.h"
#include "out.h"
#include "sysinfo.h"

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    out_init();
    led_init();
    si_init();

    out_msg("");
    out_msg("vhs-netcam F0 probe %s. Type help.", esp_app_get_description()->version);
    si_emit_boot();
    si_emit_mem("boot");
    net_init();
    si_emit_mem("wifi_started");

    cli_run();
}
