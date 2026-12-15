// Chip facts, memory and temperature for the probe's lines.
#pragma once

#include "report.h"

#ifdef __cplusplus
extern "C" {
#endif

void si_init(void);
// The chip's internal sensor in degrees C (the die, not the board's surface);
// NAN when unavailable.
float si_temp_c(void);
// Adds heap_int, heap_int_min, heap_int_big, psram, psram_min, psram_big (KiB).
void si_rep_mem(rep_t *r);
// Adds temp (C, one decimal) and up (seconds since boot).
void si_rep_temp_up(rep_t *r);
void si_emit_mem(const char *tag);
void si_emit_boot(void);
// Starts or stops the periodic "F0 stat" line (every_s 0 = off).
void si_stats_every(int every_s);
// Last 3 bytes of the Wi-Fi MAC as 6 hex digits (the device id).
const char *si_id(void);

#ifdef __cplusplus
}
#endif
