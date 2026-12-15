#include "pair.h"

#include "config.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "out.h"
#include "policy.h"

static pairwin_t s_pw;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void emit(const char *state, const char *by)
{
    char buf[REP_LINE_MAX];
    rep_t r;
    rep_begin(&r, buf, sizeof(buf), "pair");
    rep_str(&r, "state", state);
    if (by) {
        rep_str(&r, "by", by);
    }
    rep_int(&r, "secs", PAIR_WINDOW_MS / 1000);
    out_emit(&r);
}

static void button_task(void *arg)
{
    (void)arg;
    bool was_open = false;
    for (;;) {
        bool pressed = gpio_get_level(BTN_PIN) == 0;
        uint32_t t = now_ms();
        portENTER_CRITICAL(&s_mux);
        bool opened = pw_button(&s_pw, t, pressed);
        bool open = pw_is_open(&s_pw, t);
        portEXIT_CRITICAL(&s_mux);
        if (opened) {
            emit("open", "button");
        }
        if (was_open && !open) {
            emit("closed", NULL);
        }
        was_open = open;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void pair_init(void)
{
    pw_init(&s_pw, PAIR_HOLD_MS, PAIR_WINDOW_MS);
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BTN_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    xTaskCreatePinnedToCore(button_task, "button", 3584, NULL, 2, NULL, 1);
}

bool pair_window_open(void)
{
    portENTER_CRITICAL(&s_mux);
    bool open = pw_is_open(&s_pw, now_ms());
    portEXIT_CRITICAL(&s_mux);
    return open;
}

uint32_t pair_remaining_ms(void)
{
    portENTER_CRITICAL(&s_mux);
    uint32_t ms = pw_remaining_ms(&s_pw, now_ms());
    portEXIT_CRITICAL(&s_mux);
    return ms;
}

void pair_open(void)
{
    portENTER_CRITICAL(&s_mux);
    pw_open(&s_pw, now_ms());
    portEXIT_CRITICAL(&s_mux);
    emit("open", "console");
}

void pair_close(void)
{
    portENTER_CRITICAL(&s_mux);
    pw_close(&s_pw);
    portEXIT_CRITICAL(&s_mux);
}

bool pair_take(void)
{
    portENTER_CRITICAL(&s_mux);
    bool ok = pw_take(&s_pw, now_ms());
    portEXIT_CRITICAL(&s_mux);
    if (ok) {
        emit("paired", NULL);
    }
    return ok;
}
