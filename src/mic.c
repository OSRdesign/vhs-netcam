#include "mic.h"

#include <math.h>
#include <string.h>

#include "aclock.h"
#include "config.h"
#include "driver/i2s_pdm.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "out.h"
#include "stats.h"

#define DMA_FRAMES 256   // samples per DMA buffer: one overflow loses this many
#define DMA_DESCS 8      // 2048 samples (128 ms at 16 kHz) of DMA depth
#define MAX_SINKS 2

typedef struct {
    mic_sink_t fn;
    void *ctx;
} sink_t;

static i2s_chan_handle_t s_rx;
static bool s_ok;
static int s_rate = DEF_MIC_RATE;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_sink_lock;   // held while sinks are called or changed
static sink_t s_sinks[MAX_SINKS];
static volatile bool s_running;
static volatile uint32_t s_overflows;

// Status (written by the task)
static volatile uint64_t s_samples;
static volatile uint32_t s_ovf_run;
static volatile uint64_t s_lost;
static volatile double s_dbfs = -120.0;
static volatile double s_dc;

static bool IRAM_ATTR on_overflow(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx)
{
    (void)h;
    (void)e;
    (void)ctx;
    s_overflows++;
    return false;
}

static int sink_count(void)
{
    int n = 0;
    for (int i = 0; i < MAX_SINKS; i++) {
        n += s_sinks[i].fn != NULL;
    }
    return n;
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

static void mic_task(void *arg)
{
    (void)arg;
    int16_t *block = heap_caps_malloc(MIC_BLOCK * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    for (;;) {
        // Off: wait for a sink.
        while (sink_count() == 0) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
        }
        esp_err_t e = i2s_channel_enable(s_rx);
        if (e != ESP_OK) {
            emit_err(esp_err_to_name(e));
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        s_running = true;
        aclock_t ac;
        ac_init(&ac, s_rate);
        uint64_t pos = 0;
        uint32_t ovf_seen = s_overflows;
        s_samples = 0;
        s_ovf_run = 0;
        s_lost = 0;
        mic_acc_t acc;
        mic_acc_reset(&acc);
        int64_t next_level = esp_timer_get_time() + 1000000;
        bool first = true;

        while (sink_count() > 0) {
            size_t got = 0;
            e = i2s_channel_read(s_rx, block, MIC_BLOCK * sizeof(int16_t), &got, 200);
            int64_t now = esp_timer_get_time();
            if (e != ESP_OK || got == 0) {
                continue;
            }
            size_t n = got / sizeof(int16_t);
            // Lost DMA buffers move the position on, so time stays true.
            uint32_t ovf = s_overflows;
            bool lost = false;
            if (ovf != ovf_seen) {
                uint32_t k = ovf - ovf_seen;
                ovf_seen = ovf;
                if (!first) {
                    pos += (uint64_t)k * DMA_FRAMES;
                    s_lost += (uint64_t)k * DMA_FRAMES;
                    s_ovf_run += k;
                    lost = true;
                }
            }
            first = false;
            uint64_t start = pos;
            pos += n;
            ac_update(&ac, now, pos);
            mic_block_t b = {
                .samples = block,
                .n = n,
                .pos = start,
                .t_us = ac_time_of(&ac, start),
                .lost = lost,
            };
            xSemaphoreTake(s_sink_lock, portMAX_DELAY);
            for (int i = 0; i < MAX_SINKS; i++) {
                if (s_sinks[i].fn) {
                    s_sinks[i].fn(&b, s_sinks[i].ctx);
                }
            }
            xSemaphoreGive(s_sink_lock);
            s_samples += n;
            mic_acc_add(&acc, block, n);
            if (now >= next_level) {
                s_dbfs = mic_rms_dbfs(&acc);
                s_dc = mic_dc(&acc);
                mic_acc_reset(&acc);
                next_level += 1000000;
            }
        }
        i2s_channel_disable(s_rx);
        s_running = false;
    }
}

static esp_err_t init_mode(int rate)
{
    i2s_pdm_rx_config_t cfg = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG((uint32_t)rate),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = MIC_PIN_CLK,
            .din = MIC_PIN_DATA,
            .invert_flags = {.clk_inv = false},
        },
    };
    return i2s_channel_init_pdm_rx_mode(s_rx, &cfg);
}

bool mic_init(int rate)
{
    s_rate = (rate == 32000) ? 32000 : 16000;
    s_sink_lock = xSemaphoreCreateMutex();
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.dma_desc_num = DMA_DESCS;
    chan.dma_frame_num = DMA_FRAMES;
    esp_err_t e = i2s_new_channel(&chan, NULL, &s_rx);
    if (e == ESP_OK) {
        // This takes the microphone's DMA channel; it is kept until power-off.
        e = init_mode(s_rate);
    }
    if (e == ESP_OK) {
        i2s_event_callbacks_t cbs = {.on_recv_q_ovf = on_overflow};
        e = i2s_channel_register_event_callback(s_rx, &cbs, NULL);
    }
    if (e != ESP_OK) {
        emit_err(esp_err_to_name(e));
        if (s_rx) {
            i2s_del_channel(s_rx);
            s_rx = NULL;
        }
        return false;
    }
    s_ok = xTaskCreatePinnedToCore(mic_task, "mic", 4096, NULL, 7, &s_task, 1) == pdPASS;
    return s_ok;
}

bool mic_ok(void)
{
    return s_ok;
}

bool mic_add_sink(mic_sink_t sink, void *ctx)
{
    if (!s_ok) {
        return false;
    }
    bool added = false;
    xSemaphoreTake(s_sink_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_SINKS; i++) {
        if (!s_sinks[i].fn) {
            s_sinks[i].fn = sink;
            s_sinks[i].ctx = ctx;
            added = true;
            break;
        }
    }
    xSemaphoreGive(s_sink_lock);
    if (added) {
        xTaskNotifyGive(s_task);
    }
    return added;
}

void mic_remove_sink(mic_sink_t sink, void *ctx)
{
    if (!s_sink_lock) {
        return;
    }
    // Once this returns, the sink is not being called and never will be.
    xSemaphoreTake(s_sink_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_SINKS; i++) {
        if (s_sinks[i].fn == sink && s_sinks[i].ctx == ctx) {
            s_sinks[i].fn = NULL;
            s_sinks[i].ctx = NULL;
        }
    }
    xSemaphoreGive(s_sink_lock);
}

bool mic_running(void)
{
    return s_running;
}

int mic_rate(void)
{
    return s_rate;
}

bool mic_set_rate(int rate)
{
    if ((rate != 16000 && rate != 32000) || !s_ok || sink_count() > 0 || s_running) {
        return false;
    }
    if (rate == s_rate) {
        return true;
    }
    i2s_pdm_rx_clk_config_t clk = I2S_PDM_RX_CLK_DEFAULT_CONFIG((uint32_t)rate);
    if (i2s_channel_reconfig_pdm_rx_clock(s_rx, &clk) != ESP_OK) {
        return false;
    }
    s_rate = rate;
    return true;
}

void mic_status(mic_status_t *st)
{
    st->running = s_running;
    st->rate = s_rate;
    st->samples = s_samples;
    st->overflows = s_ovf_run;
    st->lost_samples = s_lost;
    st->rms_dbfs = s_running ? s_dbfs : NAN;
    st->dc = s_running ? s_dc : NAN;
}
