// vhs-netcam: network camera firmware for VHS on the Seeed XIAO ESP32S3 Sense.
//
// Picture, sound and the camera's clock over one HTTP connection (GET /av,
// PROTOCOL.md), plain MJPEG and snapshots for other viewers, recordings on
// the microSD card, token pairing with the BOOT button, home Wi-Fi or the
// camera's own network, and a USB serial console ("NC <kind> key=value ..."
// lines). See README.md.

#include "av.h"
#include "bootloader_random.h"
#include "cam.h"
#include "cli.h"
#include "config.h"
#include "esp_app_desc.h"
#include "health.h"
#include "http.h"
#include "led.h"
#include "mic.h"
#include "nvs_flash.h"
#include "out.h"
#include "pair.h"
#include "rec.h"
#include "sd.h"
#include "store.h"
#include "sysinfo.h"
#include "wifi.h"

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
    store_init();
    // A true random source before the radio runs (the SAR ADC's noise): the
    // pairing token, the own network's passphrase and the boot id.
    bootloader_random_enable();
    si_new_boot_id();
    store_ensure_secrets();
    bootloader_random_disable();
    si_temp_init();

    out_msg("");
    out_msg("vhs-netcam %s. Type help.", esp_app_get_description()->version);
    si_emit_boot();
    si_emit_mem("boot");

    // The microphone's channel first, kept for good: the camera then never
    // sees the microphone's DMA channel come and go (F1, problem 4b).
    mic_init(store()->mic_rate);
    cam_service_init();
    si_emit_mem("camera_checked");

    sd_init();
    rec_init();
    av_init();
    wifi_init();
    http_start();
    pair_init();
    led_start();
    health_init();
    si_emit_mem("started");

    cli_run();
}
