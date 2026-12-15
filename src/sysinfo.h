// Chip facts, memory and temperature for the console's lines and /status.
#pragma once

#include "report.h"

#ifdef __cplusplus
extern "C" {
#endif

// The device ids (from the MAC).
void si_init(void);
// The chip's temperature sensor.
void si_temp_init(void);
// The chip's internal sensor in degrees C (the die, not the board's surface);
// NAN when unavailable.
float si_temp_c(void);
// Adds heap_int, heap_int_min, heap_int_big, psram, psram_min, psram_big (KiB).
void si_rep_mem(rep_t *r);
// Adds temp (C, one decimal) and up (seconds since boot).
void si_rep_temp_up(rep_t *r);
void si_emit_mem(const char *tag);
void si_emit_boot(void);
// Last 3 bytes of the Wi-Fi MAC as 6 hex digits (the device id).
const char *si_id(void);
// Last 2 bytes, 4 hex digits (the names VHS-CAM-XXXX, vhs-cam-xxxx).
const char *si_short_id(void);
// 8 hex digits, random at each start (set by si_new_boot_id once the radio runs).
const char *si_boot_id(void);
void si_new_boot_id(void);
// Restarts the local minimum of free memory (mem mark): heap_int_min and
// psram_min then count from now.
void si_mem_mark(void);
const char *si_reset_reason(void);

#ifdef __cplusplus
}
#endif
