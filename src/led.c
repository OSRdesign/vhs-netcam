#include "led.h"

#include "av.h"
#include "config.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pair.h"
#include "rec.h"
#include "wifi.h"

static SemaphoreHandle_t s_lock;   // the pin: patterns versus the card driver
static volatile bool s_released;
static volatile led_pattern_t s_pattern = LED_SLOW;

static void config_output(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << LED_PIN,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io);
    gpio_set_level(LED_PIN, 1);   // off
}

void led_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    config_output();
    s_released = false;
}

static void led_task(void *arg)
{
    (void)arg;
    for (;;) {
        led_pattern_t p = led_choose(pair_window_open(), av_busy() || rec_running(), wifi_joining(),
                                     wifi_reachable());
        s_pattern = p;
        uint32_t t = (uint32_t)(esp_timer_get_time() / 1000);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (!s_released) {
            gpio_set_level(LED_PIN, led_level(p, t) ? 0 : 1);
        }
        xSemaphoreGive(s_lock);
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}

void led_start(void)
{
    xTaskCreatePinnedToCore(led_task, "led", 2048, NULL, 1, NULL, 1);
}

void led_release(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    gpio_set_level(LED_PIN, 1);   // off, and CS idle (high) until the SPI driver takes it
    s_released = true;
    xSemaphoreGive(s_lock);
}

void led_reclaim(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    config_output();
    s_released = false;
    xSemaphoreGive(s_lock);
}

bool led_released(void)
{
    return s_released;
}

led_pattern_t led_pattern(void)
{
    return s_pattern;
}
