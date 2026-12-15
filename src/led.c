#include "led.h"

#include "config.h"
#include "driver/gpio.h"

void led_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << LED_PIN,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io);
    led_set(false);
}

void led_set(bool on)
{
    gpio_set_level(LED_PIN, on ? 0 : 1);
}
