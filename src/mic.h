// The PDM microphone service. The I2S channel is made once at start, before
// the camera's first start, and kept (F1, problem 4b: the camera stopped
// giving frames after the microphone's driver had come and gone); it is only
// enabled while a user (the /av stream, the recorder) wants sound.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MIC_BLOCK 512   // samples per read: 32 ms at 16 kHz

// One block for a sink: mono S16 samples, the position of the first sample
// (counted from the microphone's start, lost samples included), its device
// time (esp_timer us), and whether samples were lost just before it.
typedef struct {
    const int16_t *samples;
    size_t n;
    uint64_t pos;
    int64_t t_us;
    bool lost;
} mic_block_t;

// Runs in the microphone task: keep it short (copy and return).
typedef void (*mic_sink_t)(const mic_block_t *b, void *ctx);

// Makes the channel (call before cam_service_init). False when the driver failed.
bool mic_init(int rate);
bool mic_ok(void);
// Adds a sink; the microphone runs while any is set. At most 2.
bool mic_add_sink(mic_sink_t sink, void *ctx);
void mic_remove_sink(mic_sink_t sink, void *ctx);
bool mic_running(void);
int mic_rate(void);
// Changes the rate (16000 or 32000) while no sink is set. False otherwise.
bool mic_set_rate(int rate);

typedef struct {
    bool running;
    int rate;
    uint64_t samples;       // read since the start of this run
    uint32_t overflows;     // DMA overflows (lost blocks) this run
    uint64_t lost_samples;
    double rms_dbfs;        // last second
    double dc;              // last second's mean
} mic_status_t;
void mic_status(mic_status_t *st);

#ifdef __cplusplus
}
#endif
