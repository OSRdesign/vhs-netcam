// The XIAO's user LED (GPIO21, lit when low): on while the camera runs.
#pragma once

#include <stdbool.h>

void led_init(void);
void led_set(bool on);
