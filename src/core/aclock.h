// Timestamps for the microphone's samples (pure C, tested on the PC).
//
// The microphone and esp_timer run from the same crystal, so the time of
// sample position p is base + p / rate, with one constant base. Each read
// gives a candidate base: the moment the read returned minus the duration of
// every sample up to the read's end. A read never returns before its last
// sample arrived, so every candidate is late by the read's scheduling delay
// and the smallest candidate is the best: the base follows the minimum.
//
// Two guards: the base creeps up by relax_us per read, so a too-early base
// (a miscounted loss) heals; and when every candidate for jump_reads reads
// sits more than jump_us above the base, the base jumps to their minimum.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int rate;            // samples per second
    bool have;           // a base exists
    int64_t base_us;     // time of sample position 0
    int64_t relax_us;    // upward creep per read
    int64_t jump_us;     // a lead this big ...
    int jump_reads;      // ... for this many reads in a row moves the base at once
    int above;           // reads in a row above base + jump_us
    int64_t above_min;   // smallest candidate among them
} aclock_t;

void ac_init(aclock_t *ac, int rate);
// A read ended at sample position pos_end (exclusive; lost samples counted)
// and returned at now_us. Updates the base.
void ac_update(aclock_t *ac, int64_t now_us, uint64_t pos_end);
// Device time of sample position pos (valid once ac_update was called).
int64_t ac_time_of(const aclock_t *ac, uint64_t pos);

#ifdef __cplusplus
}
#endif
