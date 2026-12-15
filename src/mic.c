#include "mic.h"

#include <math.h>
#include <stdlib.h>

#include "config.h"
#include "driver/i2s_pdm.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "out.h"
#include "stats.h"
#include "sysinfo.h"

#define MIC_BLOCK 512   // samples per read: 32 ms at 16 kHz

static volatile bool s_running;
static volatile bool s_stop;
static volatile uint32_t s_overflows;
static volatile double s_last_dbfs = -120.0;
static int s_secs;
static int s_rate;
static mic_sink_t volatile s_sink;

static bool IRAM_ATTR on_overflow(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx)
{
    (void)h;
    (void)e;
    (void)ctx;
    s_overflows++;
    return false;
}

static void emit_err(const char *err)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "err");
    rep_str(&r, "in", "mic");
    rep_str(&r, "err", err);
    out_emit(&r);
}

static void add_levels(rep_t *r, const mic_acc_t *m)
{
    rep_fix(r, "rms_dbfs", mic_rms_dbfs(m), 1);
    rep_fix(r, "peak_dbfs", mic_peak_dbfs(m), 1);
    rep_fix(r, "dc", mic_dc(m), 1);
    rep_int(r, "min", m->min);
    rep_int(r, "max", m->max);
    rep_int(r, "clipped", m->clipped);
}

static void mic_task(void *arg)
{
    (void)arg;
    i2s_chan_handle_t rx = NULL;
    int16_t *block = malloc(MIC_BLOCK * sizeof(int16_t));
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    esp_err_t err = block ? i2s_new_channel(&chan_cfg, NULL, &rx) : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        i2s_pdm_rx_config_t cfg = {
            .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG((uint32_t)s_rate),
            .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
            .gpio_cfg = {
                .clk = MIC_PIN_CLK,
                .din = MIC_PIN_DATA,
                .invert_flags = {.clk_inv = false},
            },
        };
        err = i2s_channel_init_pdm_rx_mode(rx, &cfg);
    }
    if (err == ESP_OK) {
        i2s_event_callbacks_t cbs = {.on_recv_q_ovf = on_overflow};
        i2s_channel_register_event_callback(rx, &cbs, NULL);
        err = i2s_channel_enable(rx);
    }
    if (err != ESP_OK) {
        emit_err(esp_err_to_name(err));
        if (rx) {
            i2s_del_channel(rx);
        }
        free(block);
        s_running = false;
        vTaskDelete(NULL);
        return;
    }

    s_overflows = 0;
    mic_acc_t sec_acc, all_acc;
    mic_acc_reset(&sec_acc);
    mic_acc_reset(&all_acc);
    uint32_t read_errors = 0;
    uint64_t samples_all = 0;
    uint64_t samples_after_first = 0;
    int64_t t_first = 0;         // when the first block came back
    int64_t t_last = 0;
    int64_t t0 = esp_timer_get_time();
    int64_t next_report = t0 + 1000000;
    uint32_t sec_samples = 0;
    int sec = 0;

    while (!s_stop && (s_secs == 0 || esp_timer_get_time() - t0 < (int64_t)s_secs * 1000000)) {
        size_t got = 0;
        esp_err_t e = i2s_channel_read(rx, block, MIC_BLOCK * sizeof(int16_t), &got, 1000);
        int64_t now = esp_timer_get_time();
        if (e != ESP_OK) {
            read_errors++;
            continue;
        }
        size_t n = got / sizeof(int16_t);
        if (t_first == 0) {
            t_first = now;
        } else {
            samples_after_first += n;
        }
        t_last = now;
        samples_all += n;
        sec_samples += (uint32_t)n;
        mic_sink_t sink = s_sink;
        if (sink) {
            // Time of the block's first sample: the read returns when the last one arrived.
            sink(block, n, now - (int64_t)n * 1000000 / s_rate);
        }
        mic_acc_add(&sec_acc, block, n);
        mic_acc_add(&all_acc, block, n);

        if (now >= next_report) {
            sec++;
            s_last_dbfs = mic_rms_dbfs(&sec_acc);
            if (s_sink) {
                // Recording: the rec lines carry the level; no line every second.
                mic_acc_reset(&sec_acc);
                sec_samples = 0;
                next_report += 1000000;
                continue;
            }
            char buf[REP_LINE_MAX];
            rep_t r;
            rep_begin(&r, buf, sizeof(buf), "mic");
            rep_int(&r, "sec", sec);
            rep_int(&r, "rate", s_rate);
            rep_int(&r, "got", sec_samples);
            add_levels(&r, &sec_acc);
            rep_int(&r, "ovf", s_overflows);
            rep_int(&r, "rd_err", read_errors);
            out_emit(&r);
            mic_acc_reset(&sec_acc);
            sec_samples = 0;
            next_report += 1000000;
        }
    }

    i2s_channel_disable(rx);
    i2s_del_channel(rx);
    free(block);

    double span = (t_last - t_first) / 1e6;
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "mic_end");
    rep_fix(&r, "secs", (esp_timer_get_time() - t0) / 1e6, 2);
    rep_int(&r, "rate", s_rate);
    rep_int(&r, "samples", (long long)samples_all);
    rep_fix(&r, "rate_meas", span > 0 ? samples_after_first / span : 0, 1);
    add_levels(&r, &all_acc);
    rep_int(&r, "ovf", s_overflows);
    rep_int(&r, "rd_err", read_errors);
    rep_fix(&r, "temp", si_temp_c(), 1);
    out_emit(&r);
    s_running = false;
    vTaskDelete(NULL);
}

bool mic_start(int secs, int rate)
{
    if (s_running) {
        return false;
    }
    s_secs = secs;
    s_rate = rate;
    s_stop = false;
    s_running = true;
    if (xTaskCreatePinnedToCore(mic_task, "mic", 5120, NULL, 7, NULL, 1) != pdPASS) {
        s_running = false;
        return false;
    }
    return true;
}

void mic_stop(void)
{
    s_stop = true;
}

bool mic_running(void)
{
    return s_running;
}

void mic_set_sink(mic_sink_t sink)
{
    s_sink = sink;
}

uint32_t mic_overflows(void)
{
    return s_overflows;
}

double mic_last_rms_dbfs(void)
{
    return s_last_dbfs;
}
