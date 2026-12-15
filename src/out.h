// Console output and input over the USB Serial/JTAG port.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "report.h"

#ifdef __cplusplus
extern "C" {
#endif

void out_init(void);
// Prints a finished "F0 ..." line.
void out_emit(const rep_t *r);
// Prints one human line (printf format, newline added).
void out_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Writes raw bytes (the console's echo).
void out_raw(const char *buf, size_t len);

// Blocks for one line from the console. secret: nothing typed is echoed.
// Returns false on Ctrl-C. Lines longer than cap-1 are cut.
bool out_readline(const char *prompt, char *line, size_t cap, bool secret);

// Overwrites memory so a password does not linger.
void secure_zero(void *p, size_t n);

#ifdef __cplusplus
}
#endif
