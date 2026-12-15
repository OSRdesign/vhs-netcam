// Small running statistics for the probe (pure C, tested on the PC).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Count, sum, min, max and spread of unsigned samples (frame sizes, intervals).
typedef struct {
    uint32_t n;
    double sum;
    double sumsq;
    uint32_t min;
    uint32_t max;
} acc_t;

void acc_reset(acc_t *a);
void acc_add(acc_t *a, uint32_t v);
double acc_avg(const acc_t *a);   // 0 when empty
double acc_sd(const acc_t *a);    // population standard deviation, 0 when n < 2

// Microphone block statistics over S16 samples.
typedef struct {
    uint64_t n;
    int64_t sum;
    double sumsq;
    int16_t min;
    int16_t max;
    uint32_t clipped;   // samples at -32768 or 32767
} mic_acc_t;

void mic_acc_reset(mic_acc_t *m);
void mic_acc_add(mic_acc_t *m, const int16_t *s, size_t count);
double mic_dc(const mic_acc_t *m);         // mean sample value
// RMS of the signal with its DC removed, in dB relative to full scale
// (a full-scale sine reads -3.0). Floor -120 for silence or no samples.
double mic_rms_dbfs(const mic_acc_t *m);
// Largest absolute sample in dBFS (floor -120).
double mic_peak_dbfs(const mic_acc_t *m);

// True when the bytes look like one whole JPEG: SOI at the start and EOI in
// the last 16 bytes (the sensor may pad after EOI).
bool jpeg_looks_whole(const uint8_t *buf, size_t len);

// The picture size from a JPEG's SOF0/SOF1/SOF2 marker (searched in the first
// 4 KB). False when none is found. The camera driver labels frames with the
// size in force when they are taken out, not when they were made, so frames
// in flight across a size change carry the wrong label: this reads the truth.
bool jpeg_dims(const uint8_t *buf, size_t len, uint16_t *w, uint16_t *h);

#ifdef __cplusplus
}
#endif
