// Pairing (report 066, 5.2): holding BOOT (GPIO0) for 3 s opens a 60 s window
// in which POST /pair answers the token once. Physical access is the proof.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void pair_init(void);
bool pair_window_open(void);
uint32_t pair_remaining_ms(void);
// Opens the window without the button (the console's "pair" command).
void pair_open(void);
void pair_close(void);
// True once per window: the caller may hand out the token. Closes the window.
bool pair_take(void);

#ifdef __cplusplus
}
#endif
