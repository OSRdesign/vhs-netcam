#include "sd.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "jsonw.h"
#include "led.h"
#include "mbedtls/sha256.h"
#include "out.h"
#include "rec.h"
#include "sd_protocol_defs.h"
#include "sdmmc_cmd.h"
#include "sysinfo.h"

#define SD_HOST SPI2_HOST
#define DIR_PATH SD_MOUNT_POINT "/" SD_REC_DIR

static SemaphoreHandle_t s_lock;
static sdmmc_card_t *s_card;
static int s_users;
static int64_t s_last_use;
static volatile bool s_job_busy;
static volatile bool s_job_stop;

// ---- names -------------------------------------------------------------------

bool sd_name_ok(const char *name)
{
    // rec-NNNN.vrec
    if (!name || strlen(name) != 13 || strncmp(name, "rec-", 4) != 0 || strcmp(name + 8, ".vrec") != 0) {
        return false;
    }
    for (int i = 4; i < 8; i++) {
        if (name[i] < '0' || name[i] > '9') {
            return false;
        }
    }
    return true;
}

bool sd_path(const char *name, char *path, size_t cap)
{
    if (!sd_name_ok(name)) {
        return false;
    }
    int n = snprintf(path, cap, DIR_PATH "/%s", name);
    return n > 0 && (size_t)n < cap;
}

bool sd_ensure_dir(void)
{
    if (!s_card) {
        return false;
    }
    struct stat st;
    if (stat(DIR_PATH, &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    return mkdir(DIR_PATH, 0775) == 0;
}

bool sd_next_rec_name(char *name, size_t cap)
{
    DIR *d = opendir(DIR_PATH);
    int max = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (sd_name_ok(e->d_name)) {
                int v = atoi(e->d_name + 4);
                if (v > max) {
                    max = v;
                }
            }
        }
        closedir(d);
    }
    if (max >= 9999) {
        return false;
    }
    snprintf(name, cap, "rec-%04d.vrec", max + 1);
    return true;
}

uint64_t sd_free_bytes(void)
{
    uint64_t total = 0, freeb = 0;
    if (!s_card || esp_vfs_fat_info(SD_MOUNT_POINT, &total, &freeb) != ESP_OK) {
        return 0;
    }
    return freeb;
}

void *sd_alloc_io(size_t size, bool *internal)
{
    void *p = heap_caps_aligned_alloc(4, size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (p) {
        *internal = true;
        return p;
    }
    *internal = false;
    return heap_caps_aligned_alloc(4, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

// ---- mount ---------------------------------------------------------------------

static bool mount_locked(const char **err)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sd_mount");
    rep_int(&r, "khz", SD_KHZ);
    int64_t t0 = esp_timer_get_time();
    // Never format: a card without a readable FAT file system is left alone.
    esp_vfs_fat_mount_config_t mc = {
        .format_if_mount_failed = false,
        .max_files = 4,
        .allocation_unit_size = 0,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };
    // GPIO21 is the LED and the card's CS: the SPI driver takes it from here.
    led_release();
    gpio_set_pull_mode(SD_PIN_MISO, GPIO_PULLUP_ONLY);
    spi_bus_config_t bus = {
        .mosi_io_num = SD_PIN_MOSI,
        .miso_io_num = SD_PIN_MISO,
        .sclk_io_num = SD_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    esp_err_t e = spi_bus_initialize(SD_HOST, &bus, SPI_DMA_CH_AUTO);
    if (e != ESP_OK) {
        rep_str(&r, "ok", "0");
        rep_str(&r, "err", esp_err_to_name(e));
        out_emit(&r);
        led_reclaim();
        *err = "spi_bus";
        return false;
    }
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_HOST;
    host.max_freq_khz = SD_KHZ;
    sdspi_device_config_t dev = SDSPI_DEVICE_CONFIG_DEFAULT();
    dev.gpio_cs = SD_PIN_CS;
    dev.host_id = SD_HOST;
    sdmmc_card_t *card = NULL;
    e = esp_vfs_fat_sdspi_mount(SD_MOUNT_POINT, &host, &dev, &mc, &card);
    rep_int(&r, "ms", (esp_timer_get_time() - t0) / 1000);
    if (e != ESP_OK) {
        rep_str(&r, "ok", "0");
        rep_str(&r, "err", esp_err_to_name(e));
        // ESP_FAIL: the card answered but holds no FAT file system it can mount.
        *err = e == ESP_FAIL ? "no_fat_filesystem" : "no_card";
        rep_str(&r, "hint", *err);
        out_emit(&r);
        spi_bus_free(SD_HOST);
        led_reclaim();
        return false;
    }
    s_card = card;
    rep_str(&r, "ok", "1");
    rep_int(&r, "real_khz", card->real_freq_khz);
    out_emit(&r);
    return true;
}

static void unmount_locked(void)
{
    if (!s_card) {
        return;
    }
    esp_err_t e = esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_card);
    s_card = NULL;
    spi_bus_free(SD_HOST);
    led_reclaim();
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sd_umount");
    rep_str(&r, "ok", e == ESP_OK ? "1" : "0");
    out_emit(&r);
}

bool sd_acquire(const char **err)
{
    const char *dummy;
    if (!err) {
        err = &dummy;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_card != NULL || mount_locked(err);
    if (ok) {
        s_users++;
        s_last_use = esp_timer_get_time();
    }
    xSemaphoreGive(s_lock);
    return ok;
}

void sd_release(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_users > 0) {
        s_users--;
    }
    s_last_use = esp_timer_get_time();
    xSemaphoreGive(s_lock);
}

bool sd_mounted(void)
{
    return s_card != NULL;
}

bool sd_unmount_now(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_users == 0;
    if (ok) {
        unmount_locked();
    }
    xSemaphoreGive(s_lock);
    return ok;
}

static void idle_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_card && s_users == 0 && esp_timer_get_time() - s_last_use > SD_IDLE_UNMOUNT_S * 1000000LL) {
            unmount_locked();
        }
        xSemaphoreGive(s_lock);
    }
}

void sd_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(idle_task, "sdidle", 4096, NULL, 2, NULL, 0);
}

// ---- facts and listing ---------------------------------------------------------

void sd_emit_info(void)
{
    const char *err = NULL;
    if (!sd_acquire(&err)) {
        out_msg("The card cannot be used: %s.", err);
        return;
    }
    sdmmc_card_t *c = s_card;
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sd_info");
    const char *type = "SDSC";
    if (c->is_mmc) {
        type = "MMC";
    } else if (c->ocr & SD_OCR_SDHC_CAP) {
        uint64_t bytes = (uint64_t)c->csd.capacity * c->csd.sector_size;
        type = bytes > 34359738368ULL ? "SDXC" : "SDHC";
    }
    rep_str(&r, "type", type);
    rep_fix(&r, "card_mb", (double)c->csd.capacity * c->csd.sector_size / 1e6, 0);
    rep_int(&r, "khz", c->real_freq_khz);
    uint64_t total = 0, freeb = 0;
    esp_vfs_fat_info(SD_MOUNT_POINT, &total, &freeb);
    rep_fix(&r, "fs_mb", total / 1e6, 0);
    rep_fix(&r, "free_mb", freeb / 1e6, 0);
    out_emit(&r);
    sd_release();
}

void sd_list(void)
{
    const char *err = NULL;
    if (!sd_acquire(&err)) {
        out_msg("The card cannot be used: %s.", err);
        return;
    }
    int files = 0;
    uint64_t bytes = 0;
    DIR *d = opendir(DIR_PATH);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL && files < 500) {
            char path[300];
            struct stat st;
            if (!sd_path(e->d_name, path, sizeof(path)) || stat(path, &st) != 0) {
                continue;
            }
            char buf[REP_LINE_MAX];
            rep_t r;
            rep_begin(&r, buf, sizeof(buf), "sd_ls");
            rep_str(&r, "name", e->d_name);
            rep_int(&r, "size", (long long)st.st_size);
            rep_int(&r, "recording", rec_is_file(e->d_name) ? 1 : 0);
            out_emit(&r);
            files++;
            bytes += (uint64_t)st.st_size;
        }
        closedir(d);
    }
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sd_ls_end");
    rep_str(&r, "dir", "/" SD_REC_DIR);
    rep_int(&r, "files", files);
    rep_int(&r, "bytes", (long long)bytes);
    rep_fix(&r, "free_mb", sd_free_bytes() / 1e6, 0);
    out_emit(&r);
    sd_release();
}

char *sd_list_json(const char **err)
{
    if (!sd_acquire(err)) {
        return NULL;
    }
    const size_t cap = 16384;
    char *out = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out) {
        *err = "no_memory";
        sd_release();
        return NULL;
    }
    jw_t w;
    jw_init(&w, out, cap);
    jw_obj(&w, NULL);
    jw_str(&w, "dir", "/" SD_REC_DIR);
    jw_arr(&w, "files");
    DIR *d = opendir(DIR_PATH);
    if (d) {
        struct dirent *e;
        int n = 0;
        while ((e = readdir(d)) != NULL && n < 200) {
            char path[300];
            struct stat st;
            if (!sd_path(e->d_name, path, sizeof(path)) || stat(path, &st) != 0) {
                continue;
            }
            jw_obj(&w, NULL);
            jw_str(&w, "name", e->d_name);
            jw_int(&w, "size", (long long)st.st_size);
            jw_bool(&w, "recording", rec_is_file(e->d_name));
            jw_obj_end(&w);
            n++;
        }
        closedir(d);
    }
    jw_arr_end(&w);
    uint64_t total = 0, freeb = 0;
    esp_vfs_fat_info(SD_MOUNT_POINT, &total, &freeb);
    jw_int(&w, "free_mb", (long long)(freeb / 1000000));
    jw_int(&w, "total_mb", (long long)(total / 1000000));
    jw_obj_end(&w);
    sd_release();
    if (!jw_done(&w)) {
        heap_caps_free(out);
        *err = "too_many_files";
        return NULL;
    }
    return out;
}

int sd_rm(const char *name)
{
    const char *err = NULL;
    if (!sd_acquire(&err)) {
        return 0;
    }
    int removed = 0;
    if (strcmp(name, "all") == 0) {
        char (*names)[16] = heap_caps_malloc(200 * 16, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        int n = 0;
        DIR *d = names ? opendir(DIR_PATH) : NULL;
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL && n < 200) {
                if (sd_name_ok(e->d_name) && !rec_is_file(e->d_name)) {
                    snprintf(names[n++], 16, "%s", e->d_name);
                }
            }
            closedir(d);
        }
        for (int i = 0; i < n; i++) {
            removed += sd_rm(names[i]);
        }
        heap_caps_free(names);
        sd_release();
        return removed;
    }
    char path[300];
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sd_rm");
    rep_str(&r, "name", name);
    if (!sd_path(name, path, sizeof(path))) {
        rep_str(&r, "ok", "0");
        rep_str(&r, "err", "not_a_recording");
    } else if (rec_is_file(name)) {
        rep_str(&r, "ok", "0");
        rep_str(&r, "err", "recording");
    } else if (unlink(path) != 0) {
        rep_str(&r, "ok", "0");
        rep_str(&r, "err", strerror(errno));
    } else {
        rep_str(&r, "ok", "1");
        removed = 1;
    }
    out_emit(&r);
    sd_release();
    return removed;
}

// ---- checksum job -----------------------------------------------------------------

bool sd_job_busy(void)
{
    return s_job_busy;
}

void sd_stop(void)
{
    s_job_stop = true;
}

static char s_sum_name[16];

static void sum_task(void *arg)
{
    (void)arg;
    char path[300];
    sd_path(s_sum_name, path, sizeof(path));
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sdsum");
    rep_str(&r, "name", s_sum_name);
    bool internal = false;
    const size_t bs = 16384;
    uint8_t *data = sd_alloc_io(bs, &internal);
    int fd = data ? open(path, O_RDONLY) : -1;
    if (fd < 0) {
        rep_str(&r, "err", data ? strerror(errno) : "no_memory");
        out_emit(&r);
    } else {
        mbedtls_sha256_context ctx;
        mbedtls_sha256_init(&ctx);
        mbedtls_sha256_starts(&ctx, 0);
        uint64_t bytes = 0;
        int64_t t0 = esp_timer_get_time();
        const char *cut = NULL;
        for (;;) {
            if (s_job_stop) {
                cut = "stop";
                break;
            }
            ssize_t got = read(fd, data, bs);
            if (got < 0) {
                cut = "read_error";
                break;
            }
            if (got == 0) {
                break;
            }
            mbedtls_sha256_update(&ctx, data, (size_t)got);
            bytes += (uint64_t)got;
        }
        close(fd);
        uint8_t dig[32];
        mbedtls_sha256_finish(&ctx, dig);
        mbedtls_sha256_free(&ctx);
        char hex[65];
        for (int i = 0; i < 32; i++) {
            snprintf(hex + 2 * i, 3, "%02x", dig[i]);
        }
        double secs = (esp_timer_get_time() - t0) / 1e6;
        rep_int(&r, "bytes", (long long)bytes);
        rep_str(&r, "sha256", cut ? "-" : hex);
        rep_fix(&r, "secs", secs, 1);
        rep_fix(&r, "MBps", secs > 0 ? bytes / secs / 1e6 : 0, 3);
        if (cut) {
            rep_str(&r, "cut", cut);
        }
        out_emit(&r);
    }
    if (data) {
        heap_caps_free(data);
    }
    sd_release();
    s_job_busy = false;
    vTaskDelete(NULL);
}

bool sd_sum_start(const char *name)
{
    if (s_job_busy || !sd_name_ok(name) || rec_is_file(name)) {
        return false;
    }
    if (!sd_acquire(NULL)) {
        return false;
    }
    snprintf(s_sum_name, sizeof(s_sum_name), "%s", name);
    s_job_stop = false;
    s_job_busy = true;
    if (xTaskCreatePinnedToCore(sum_task, "sdsum", 4096, NULL, 4, NULL, 0) != pdPASS) {
        s_job_busy = false;
        sd_release();
        return false;
    }
    return true;
}
