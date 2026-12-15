// The XIAO's user LED (GPIO21, lit when low) and its patterns (N12):
// fast blink while the pairing window is open, on while a stream or a
// recording runs, short blinks while joining, slow blink with no network,
// off when idle.
//
// GPIO21 is also the microSD card's CS: while the card is mounted the SPI
// driver owns the pin (the LED then shows card traffic) and the patterns pause.
#pragma once

#include <stdbool.h>

#include "policy.h"

#ifdef __cplusplus
extern "C" {
#endif

void led_init(void);
// Starts the pattern task.
void led_start(void);
// Hands GPIO21 to the microSD driver / takes it back.
void led_release(void);
void led_reclaim(void);
bool led_released(void);
led_pattern_t led_pattern(void);

#ifdef __cplusplus
}
#endif
