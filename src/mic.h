// The PDM microphone check: level, DC offset and the real sample rate.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Records for secs seconds (0: until mic_stop) at rate Hz, mono 16-bit, and
// prints an "F0 mic" line every second and "F0 mic_end" at the end. Runs
// beside the camera jobs. False when it already runs.
bool mic_start(int secs, int rate);
void mic_stop(void);
bool mic_running(void);
// Receives every block read (mono S16) with the time of its first sample
// (esp_timer, microseconds). Runs in the microphone task: keep it short. Set it
// before mic_start; NULL removes it. While a sink is set the per-second
// "F0 mic" lines are left out (mic_end still comes).
typedef void (*mic_sink_t)(const int16_t *samples, size_t count, int64_t t_us);
void mic_set_sink(mic_sink_t sink);
// DMA receive-queue overflows of the current or last run.
uint32_t mic_overflows(void);
// The last second's level (for the soak and stream lines).
double mic_last_rms_dbfs(void);

#ifdef __cplusplus
}
#endif
