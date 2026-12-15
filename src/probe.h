// The camera measurements: the frame-rate sweep and the heat soak.
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWEEP_MAX_LIST 10

typedef struct {
    int secs;                       // measuring time per combination
    int warm_ms;                    // frames dropped after each change
    int fb;                         // frame buffers (1-3)
    long xclk[SWEEP_MAX_LIST];      // MHz
    int n_xclk;
    int sizes[SWEEP_MAX_LIST];      // F0_SIZES indexes
    int n_sizes;
    long q[SWEEP_MAX_LIST];         // JPEG quality 0-63
    int n_q;
} sweep_args_t;

typedef struct {
    int minutes;
    int size;       // F0_SIZES index
    int q;
    int xclk;
    int fb;
    int every;      // report period in seconds
} soak_args_t;

// Each runs in its own task. False when the camera is in use.
bool probe_start_sweep(const sweep_args_t *a);
bool probe_start_soak(const soak_args_t *a);
// Ends a running sweep or soak early (it still prints its last line).
void probe_stop(void);

#ifdef __cplusplus
}
#endif
