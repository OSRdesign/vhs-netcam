// The thermal guard (F1): reads the chip's sensor every second. At
// TH_THROTTLE_C the frame-rate cap halves; at TH_PAUSE_C the camera stops (a
// stream keeps its sound, a recording ends with reason over_temp) until the
// chip is below TH_RESUME_C. Changes go to the console, /status and the /av
// stream as EVENT records. Also keeps the periodic "NC stat" line.
#pragma once

#include <stdbool.h>

#include "policy.h"

#ifdef __cplusplus
extern "C" {
#endif

void health_init(void);
th_state_t health_thermal(void);
float health_temp_max(void);   // highest reading since start
// Test hook: a fixed temperature instead of the sensor's (NAN: the sensor again).
void health_fake_temp(float c);
// Starts or stops the periodic "NC stat" line (every_s 0 = off).
void health_stats_every(int every_s);

#ifdef __cplusplus
}
#endif
