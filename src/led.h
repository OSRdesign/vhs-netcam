// The XIAO's user LED (GPIO21, lit when low): on while the camera runs.
// GPIO21 is also the microSD card's CS: while the card is mounted the LED is
// released (led_set does nothing) and led_init takes it back after unmount.
#pragma once

#include <stdbool.h>

void led_init(void);
void led_set(bool on);
// Hands GPIO21 to the microSD driver.
void led_release(void);
bool led_released(void);
