#include "led.h"

#include "config.h"
#include "driver/gpio.h"

static volatile bool s_released;

void led_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << LED_PIN,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io);
    s_released = false;
    led_set(false);
}

void led_set(bool on)
{
    if (s_released) {
        return;  // the pin is the microSD card's CS now
    }
    gpio_set_level(LED_PIN, on ? 0 : 1);
}

void led_release(void)
{
    gpio_set_level(LED_PIN, 1);  // off, and CS idle (high) until the SPI driver takes it
    s_released = true;
}

bool led_released(void)
{
    return s_released;
}
