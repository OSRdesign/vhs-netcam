#include "sd.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cam.h"
#include "config.h"
#include "ff.h"
#include "diskio_sdmmc.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led.h"
#include "mbedtls/sha256.h"
#include "out.h"
#include "rec.h"
#include "sdmmc_cmd.h"
#include "stats.h"
#include "sysinfo.h"

#define SD_HOST SPI2_HOST

static sdmmc_card_t *s_card;
static bool s_bus;
static int s_freq_khz;
static bool s_sdmmc;
static volatile bool s_job_busy;
static volatile bool s_job_stop;

static void emit_err(const char *in, const char *err)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "err");
    rep_str(&r, "in", in);
    rep_str(&r, "err", err);
    out_emit(&r);
}

// ---- names -------------------------------------------------------------------

bool sd_name_ok(const char *name)
{
    if (!name) {
        return false;
    }
    if (strcmp(name, "bench.bin") == 0) {
        return true;
    }
    // rec-NNNN.vrec
    if (strlen(name) != 13 || strncmp(name, "rec-", 4) != 0 || strcmp(name + 8, ".vrec") != 0) {
        return false;
    }
    for (int i = 4; i < 8; i++) {
        if (name[i] < '0' || name[i] > '9') {
            return false;
        }
    }
    return true;
}

bool sd_probe_path(const char *name, char *path, size_t cap)
{
    if (!sd_name_ok(name)) {
        return false;
    }
    int n = snprintf(path, cap, SD_MOUNT_POINT "/" SD_PROBE_DIR "/%s", name);
    return n > 0 && (size_t)n < cap;
}

bool sd_ensure_dir(void)
{
    if (!s_card) {
        return false;
    }
    struct stat st;
    const char *dir = SD_MOUNT_POINT "/" SD_PROBE_DIR;
    if (stat(dir, &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    if (mkdir(dir, 0775) != 0) {
        emit_err("sd_mkdir", strerror(errno));
        return false;
    }
    return true;
}

bool sd_next_rec_name(char *name, size_t cap)
{
    DIR *d = opendir(SD_MOUNT_POINT "/" SD_PROBE_DIR);
    int max = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (sd_name_ok(e->d_name) && e->d_name[0] == 'r') {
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

bool sd_mounted(void)
{
    return s_card != NULL;
}

// SD mode, 1 bit, through the S3's SDMMC host on the same four pins: CLK=SCK,
// CMD=MOSI, DAT0=MISO; DAT3 (the CS / LED pin) is held high as a GPIO.
static esp_err_t mount_sdmmc(int freq_khz, const esp_vfs_fat_mount_config_t *mc, sdmmc_card_t **card)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = freq_khz;
    host.slot = SDMMC_HOST_SLOT_1;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = SD_PIN_SCK;
    slot.cmd = SD_PIN_MOSI;
    slot.d0 = SD_PIN_MISO;
    slot.d1 = GPIO_NUM_NC;
    slot.d2 = GPIO_NUM_NC;
    slot.d3 = GPIO_NUM_NC;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    return esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot, mc, card);
}

bool sd_mount_mode(int freq_khz, bool sdmmc);

bool sd_mount(int freq_khz)
{
    return sd_mount_mode(freq_khz, false);
}

bool sd_mount_mode(int freq_khz, bool sdmmc)
{
    if (s_card) {
        sd_emit_info();
        return true;
    }
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sd_mount");
    rep_int(&r, "freq_khz", freq_khz);
    rep_str(&r, "mode", sdmmc ? "sdmmc1" : "spi");
    int64_t t0 = esp_timer_get_time();
    // Never format: a card without a readable FAT file system is left alone.
    esp_vfs_fat_mount_config_t mc = {
        .format_if_mount_failed = false,
        .max_files = 4,
        .allocation_unit_size = 0,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };
    if (sdmmc) {
        led_release();   // GPIO21 stays an output, high: DAT3 high keeps the card in SD mode
        sdmmc_card_t *card = NULL;
        esp_err_t e = mount_sdmmc(freq_khz, &mc, &card);
        rep_int(&r, "ms", (esp_timer_get_time() - t0) / 1000);
        if (e != ESP_OK) {
            rep_str(&r, "ok", "0");
            rep_str(&r, "err", esp_err_to_name(e));
            rep_str(&r, "hint", e == ESP_FAIL ? "no_fat_filesystem_not_formatting" : "card_not_answering");
            out_emit(&r);
            led_init();
            return false;
        }
        s_card = card;
        s_freq_khz = freq_khz;
        s_sdmmc = true;
        rep_str(&r, "ok", "1");
        rep_int(&r, "real_khz", card->real_freq_khz);
        si_rep_mem(&r);
        out_emit(&r);
        sd_emit_info();
        return true;
    }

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
        rep_str(&r, "stage", "spi_bus");
        out_emit(&r);
        led_init();
        return false;
    }
    s_bus = true;

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_HOST;
    host.max_freq_khz = freq_khz;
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
        rep_str(&r, "hint", e == ESP_FAIL ? "no_fat_filesystem_not_formatting" : "card_not_answering");
        out_emit(&r);
        spi_bus_free(SD_HOST);
        s_bus = false;
        led_init();
        return false;
    }
    s_card = card;
    s_freq_khz = freq_khz;
    s_sdmmc = false;
    rep_str(&r, "ok", "1");
    rep_int(&r, "real_khz", card->real_freq_khz);
    si_rep_mem(&r);
    out_emit(&r);
    sd_emit_info();
    return true;
}

void sd_unmount(void)
{
    if (!s_card) {
        out_msg("The card is not mounted.");
        return;
    }
    if (rec_running() || s_job_busy) {
        out_msg("A recording or card job runs: type stop first.");
        return;
    }
    esp_err_t e = esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_card);
    s_card = NULL;
    if (s_bus) {
        spi_bus_free(SD_HOST);
        s_bus = false;
    }
    led_init();
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sd_umount");
    rep_str(&r, "ok", e == ESP_OK ? "1" : "0");
    out_emit(&r);
}

static const char *fs_name(int t)
{
    switch (t) {
    case FS_FAT12: return "FAT12";
    case FS_FAT16: return "FAT16";
    case FS_FAT32: return "FAT32";
#if FF_FS_EXFAT
    case FS_EXFAT: return "exFAT";
#endif
    default: return "unknown";
    }
}

void sd_emit_info(void)
{
    if (!s_card) {
        out_msg("The card is not mounted (sd mount).");
        return;
    }
    sdmmc_card_t *c = s_card;
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sd_info");
    const char *type = "SDSC";
    if (c->is_mmc) {
        type = "MMC";
    } else if (c->is_sdio) {
        type = "SDIO";
    } else if (c->ocr & SD_OCR_SDHC_CAP) {
        uint64_t bytes = (uint64_t)c->csd.capacity * c->csd.sector_size;
        type = bytes > 34359738368ULL ? "SDXC" : "SDHC";
    }
    rep_str(&r, "type", type);
    rep_str(&r, "mode", s_sdmmc ? "sdmmc1" : "spi");
    char name[sizeof(c->cid.name) + 1];
    memcpy(name, c->cid.name, sizeof(c->cid.name));
    name[sizeof(c->cid.name)] = '\0';
    rep_str(&r, "name", name[0] ? name : "-");
    rep_int(&r, "mfg", c->cid.mfg_id);
    rep_int(&r, "oem", c->cid.oem_id);
    rep_int(&r, "rev", c->cid.revision);
    rep_int(&r, "date", c->cid.date);
    rep_fix(&r, "card_mb", (double)c->csd.capacity * c->csd.sector_size / 1e6, 0);
    rep_int(&r, "sector", c->csd.sector_size);
    rep_int(&r, "khz", c->real_freq_khz);
    rep_int(&r, "card_max_khz", c->max_freq_khz);
    rep_int(&r, "spec", c->scr.sd_spec);
    rep_int(&r, "au_kb", c->ssr.alloc_unit_kb);

    FATFS *fs = NULL;
    DWORD free_clust = 0;
    char drv[3] = {(char)('0' + ff_diskio_get_pdrv_card(c)), ':', 0};
    int64_t t0 = esp_timer_get_time();
    FRESULT fr = f_getfree(drv, &free_clust, &fs);
    if (fr == FR_OK && fs) {
#if FF_MAX_SS != FF_MIN_SS
        uint32_t ssize = fs->ssize;
#else
        uint32_t ssize = FF_MAX_SS;
#endif
        uint64_t clust = (uint64_t)fs->csize * ssize;
        rep_str(&r, "fs", fs_name(fs->fs_type));
        rep_int(&r, "cluster_kb", (long long)(clust / 1024));
        rep_fix(&r, "fs_mb", (double)(fs->n_fatent - 2) * clust / 1e6, 0);
        rep_fix(&r, "free_mb", (double)free_clust * clust / 1e6, 0);
        rep_int(&r, "getfree_ms", (esp_timer_get_time() - t0) / 1000);
    } else {
        rep_str(&r, "fs", "error");
        rep_int(&r, "fresult", fr);
    }
    out_emit(&r);
}

// ---- listing -------------------------------------------------------------------

void sd_list(bool root)
{
    if (!s_card) {
        out_msg("The card is not mounted (sd mount).");
        return;
    }
    const char *dir = root ? SD_MOUNT_POINT : SD_MOUNT_POINT "/" SD_PROBE_DIR;
    const char *shown = root ? "/" : "/" SD_PROBE_DIR;
    DIR *d = opendir(dir);
    if (!d) {
        char buf[REP_LINE_MAX];
        rep_t r;
        rep_begin(&r, buf, sizeof(buf), "sd_ls_end");
        rep_str(&r, "dir", shown);
        rep_str(&r, "err", strerror(errno));
        out_emit(&r);
        return;
    }
    int files = 0, dirs = 0;
    uint64_t bytes = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        struct stat st;
        bool is_dir = e->d_type == DT_DIR;
        long long size = 0;
        if (stat(path, &st) == 0) {   // metadata only, the file is not opened
            is_dir = S_ISDIR(st.st_mode);
            size = is_dir ? 0 : (long long)st.st_size;
        }
        char buf[REP_LINE_MAX];
        rep_t r;
        rep_begin(&r, buf, sizeof(buf), "sd_ls");
        rep_str(&r, "dir", shown);
        rep_str(&r, "name", e->d_name);
        rep_int(&r, "size", size);
        rep_int(&r, "isdir", is_dir ? 1 : 0);
        out_emit(&r);
        if (is_dir) {
            dirs++;
        } else {
            files++;
            bytes += (uint64_t)size;
        }
        if (files + dirs >= 500) {
            break;
        }
    }
    closedir(d);
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sd_ls_end");
    rep_str(&r, "dir", shown);
    rep_int(&r, "files", files);
    rep_int(&r, "dirs", dirs);
    rep_int(&r, "bytes", (long long)bytes);
    out_emit(&r);
}

char *sd_list_json(void)
{
    if (!s_card) {
        return NULL;
    }
    size_t cap = 4096, len = 0;
    char *out = malloc(cap);
    if (!out) {
        return NULL;
    }
    len += snprintf(out + len, cap - len, "{\"dir\":\"/" SD_PROBE_DIR "\",\"files\":[");
    DIR *d = opendir(SD_MOUNT_POINT "/" SD_PROBE_DIR);
    bool first = true;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL && len + 128 < cap) {
            char path[300];
            if (!sd_probe_path(e->d_name, path, sizeof(path))) {
                continue;
            }
            struct stat st;
            if (stat(path, &st) != 0) {
                continue;
            }
            len += snprintf(out + len, cap - len, "%s{\"name\":\"%s\",\"size\":%lld,\"recording\":%s}",
                            first ? "" : ",", e->d_name, (long long)st.st_size,
                            rec_is_file(e->d_name) ? "true" : "false");
            first = false;
        }
        closedir(d);
    }
    uint64_t total = 0, freeb = 0;
    esp_vfs_fat_info(SD_MOUNT_POINT, &total, &freeb);
    snprintf(out + len, cap - len, "],\"free_mb\":%llu,\"total_mb\":%llu}\n", (unsigned long long)(freeb / 1000000),
             (unsigned long long)(total / 1000000));
    return out;
}

int sd_rm(const char *name)
{
    if (!s_card) {
        out_msg("The card is not mounted (sd mount).");
        return 0;
    }
    int removed = 0;
    if (strcmp(name, "all") == 0) {
        DIR *d = opendir(SD_MOUNT_POINT "/" SD_PROBE_DIR);
        char names[64][16];
        int n = 0;
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL && n < 64) {
                if (sd_name_ok(e->d_name) && !rec_is_file(e->d_name)) {
                    snprintf(names[n++], sizeof(names[0]), "%s", e->d_name);
                }
            }
            closedir(d);
        }
        for (int i = 0; i < n; i++) {
            removed += sd_rm(names[i]);
        }
        return removed;
    }
    char path[300];
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sd_rm");
    rep_str(&r, "name", name);
    if (!sd_probe_path(name, path, sizeof(path))) {
        rep_str(&r, "ok", "0");
        rep_str(&r, "err", "not_a_probe_file");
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
    return removed;
}

// ---- jobs ------------------------------------------------------------------------

bool sd_job_busy(void)
{
    return s_job_busy;
}

void sd_stop(void)
{
    s_job_stop = true;
}

static bool too_hot(void)
{
    float t = si_temp_c();
    return !isnan(t) && t > SD_TEMP_LIMIT;
}

static sdbench_args_t s_bench;

// One write pass (and a read pass) of a->mib MiB in bs-byte calls.
static void bench_one(long bs, bool want_int)
{
    char path[300];
    sd_probe_path("bench.bin", path, sizeof(path));
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sdbench");
    rep_str(&r, "op", "write");
    rep_int(&r, "bs", bs);
    rep_str(&r, "src", want_int ? "int" : "psram");
    rep_int(&r, "mib", s_bench.mib);

    uint8_t *data = want_int
                        ? heap_caps_aligned_alloc(4, bs, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
                        : heap_caps_aligned_alloc(4, bs, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!data) {
        rep_str(&r, "skip", "no_memory");
        out_emit(&r);
        return;
    }
    for (long i = 0; i < bs; i++) {
        data[i] = (uint8_t)(i * 7 + (i >> 8));
    }
    long calls = (long)s_bench.mib * 1048576L / bs;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        rep_str(&r, "err", strerror(errno));
        out_emit(&r);
        heap_caps_free(data);
        return;
    }
    acc_t lat;
    acc_reset(&lat);
    uint32_t over50 = 0, over100 = 0, over250 = 0;
    size_t heap_low = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    uint64_t bytes = 0;
    const char *cut = NULL;
    int64_t t0 = esp_timer_get_time();
    for (long i = 0; i < calls; i++) {
        if (s_job_stop) {
            cut = "stop";
            break;
        }
        if ((i & 63) == 0 && too_hot()) {
            cut = "over_temp";
            break;
        }
        int64_t w0 = esp_timer_get_time();
        ssize_t w = write(fd, data, bs);
        uint32_t us = (uint32_t)(esp_timer_get_time() - w0);
        if (w != bs) {
            cut = "write_error";
            rep_str(&r, "errno", strerror(errno));
            break;
        }
        bytes += (uint64_t)bs;
        acc_add(&lat, us);
        over50 += us > 50000;
        over100 += us > 100000;
        over250 += us > 250000;
        size_t h = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (h < heap_low) {
            heap_low = h;
        }
    }
    int64_t f0 = esp_timer_get_time();
    fsync(fd);
    int64_t f1 = esp_timer_get_time();
    close(fd);
    double secs = (esp_timer_get_time() - t0) / 1e6;
    rep_fix(&r, "secs", secs, 2);
    rep_fix(&r, "MBps", secs > 0 ? bytes / secs / 1e6 : 0, 3);
    rep_fix(&r, "lat_avg_ms", acc_avg(&lat) / 1000.0, 2);
    rep_fix(&r, "lat_sd_ms", acc_sd(&lat) / 1000.0, 2);
    rep_fix(&r, "lat_max_ms", lat.n ? lat.max / 1000.0 : 0, 1);
    rep_int(&r, "over50", over50);
    rep_int(&r, "over100", over100);
    rep_int(&r, "over250", over250);
    rep_fix(&r, "fsync_ms", (f1 - f0) / 1000.0, 1);
    rep_int(&r, "heap_int_low", (long long)(heap_low / 1024));
    rep_fix(&r, "temp", si_temp_c(), 1);
    rep_str(&r, "cam", cam_owner());
    if (cut) {
        rep_str(&r, "cut", cut);
    }
    out_emit(&r);

    if (s_bench.read && !cut) {
        rep_begin(&r, buf, sizeof(buf), "sdbench");
        rep_str(&r, "op", "read");
        rep_int(&r, "bs", bs);
        rep_str(&r, "src", want_int ? "int" : "psram");
        rep_int(&r, "mib", s_bench.mib);
        fd = open(path, O_RDONLY);
        acc_reset(&lat);
        bytes = 0;
        t0 = esp_timer_get_time();
        if (fd >= 0) {
            for (;;) {
                if (s_job_stop) {
                    cut = "stop";
                    break;
                }
                int64_t w0 = esp_timer_get_time();
                ssize_t got = read(fd, data, bs);
                uint32_t us = (uint32_t)(esp_timer_get_time() - w0);
                if (got <= 0) {
                    break;
                }
                bytes += (uint64_t)got;
                acc_add(&lat, us);
            }
            close(fd);
        }
        secs = (esp_timer_get_time() - t0) / 1e6;
        rep_fix(&r, "secs", secs, 2);
        rep_fix(&r, "MBps", secs > 0 ? bytes / secs / 1e6 : 0, 3);
        rep_fix(&r, "lat_avg_ms", acc_avg(&lat) / 1000.0, 2);
        rep_fix(&r, "lat_max_ms", lat.n ? lat.max / 1000.0 : 0, 1);
        rep_int(&r, "bytes", (long long)bytes);
        rep_fix(&r, "temp", si_temp_c(), 1);
        rep_str(&r, "cam", cam_owner());
        if (cut) {
            rep_str(&r, "cut", cut);
        }
        out_emit(&r);
    }
    unlink(path);
    heap_caps_free(data);
}

static void bench_task(void *arg)
{
    (void)arg;
    si_emit_mem("sdbench_start");
    int runs = 0;
    for (int pass = 0; pass < 2 && !s_job_stop; pass++) {
        bool want_int = pass == 0;
        if ((want_int && !s_bench.src_int) || (!want_int && !s_bench.src_psram)) {
            continue;
        }
        for (int i = 0; i < s_bench.n_bs && !s_job_stop; i++) {
            if (too_hot()) {
                emit_err("sdbench", "over_temp");
                s_job_stop = true;
                break;
            }
            bench_one(s_bench.bs[i], want_int);
            runs++;
        }
    }
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "sdbench_end");
    rep_int(&r, "runs", runs);
    rep_str(&r, "reason", s_job_stop ? "stop" : "done");
    rep_fix(&r, "temp", si_temp_c(), 1);
    out_emit(&r);
    si_emit_mem("sdbench_end");
    s_job_busy = false;
    vTaskDelete(NULL);
}

bool sd_bench_start(const sdbench_args_t *a)
{
    if (!s_card || s_job_busy || rec_running()) {
        return false;
    }
    if (!sd_ensure_dir()) {
        return false;
    }
    s_bench = *a;
    s_job_stop = false;
    s_job_busy = true;
    if (xTaskCreatePinnedToCore(bench_task, "sdbench", 4096, NULL, 4, NULL, 0) != pdPASS) {
        s_job_busy = false;
        return false;
    }
    return true;
}

static char s_sum_name[16];

static void sum_task(void *arg)
{
    (void)arg;
    char path[300];
    sd_probe_path(s_sum_name, path, sizeof(path));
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
        rep_str(&r, "buf", internal ? "int" : "psram");
        if (cut) {
            rep_str(&r, "cut", cut);
        }
        out_emit(&r);
    }
    if (data) {
        heap_caps_free(data);
    }
    s_job_busy = false;
    vTaskDelete(NULL);
}

bool sd_sum_start(const char *name)
{
    if (!s_card || s_job_busy || !sd_name_ok(name) || rec_is_file(name)) {
        return false;
    }
    snprintf(s_sum_name, sizeof(s_sum_name), "%s", name);
    s_job_stop = false;
    s_job_busy = true;
    if (xTaskCreatePinnedToCore(sum_task, "sdsum", 4096, NULL, 4, NULL, 0) != pdPASS) {
        s_job_busy = false;
        return false;
    }
    return true;
}
