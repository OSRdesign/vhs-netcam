// The PDM microphone check: level, DC offset and the real sample rate.
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Records for secs seconds (0: until mic_stop) at rate Hz, mono 16-bit, and
// prints an "F0 mic" line every second and "F0 mic_end" at the end. Runs
// beside the camera jobs. False when it already runs.
bool mic_start(int secs, int rate);
void mic_stop(void);
bool mic_running(void);
// The last second's level (for the soak and stream lines).
double mic_last_rms_dbfs(void);

#ifdef __cplusplus
}
#endif
