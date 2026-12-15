// Line editor for the USB serial console (pure C, tested on the PC).
//
// Feed it one byte at a time. It collects a line, tells the caller which bytes
// to echo, and in secret mode echoes nothing at all (the Wi-Fi password is
// never shown, not even as stars). CR, LF and CR LF all end a line; backspace
// and DEL erase; Ctrl-C cancels; ANSI escape sequences (arrow keys) are dropped.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LE_MAX 128          // longest line kept, without the NUL
#define LE_ECHO_MAX 8       // most bytes one fed byte can echo

typedef enum {
    LE_NONE = 0,    // keep feeding
    LE_LINE,        // a line is ready in le->buf (NUL-terminated)
    LE_CANCEL,      // Ctrl-C: the line was thrown away
} le_result_t;

typedef struct {
    char buf[LE_MAX + 1];
    size_t len;
    bool secret;      // no echo of the typed bytes
    bool overflow;    // the line was longer than LE_MAX (the rest was dropped)
    bool done;        // the last feed returned a line: the next feed starts a new one
    bool last_cr;     // the previous byte was CR (so a following LF is ignored)
    uint8_t esc;      // escape-sequence state: 0 none, 1 after ESC, 2 inside CSI
} lineedit_t;

void le_init(lineedit_t *le);
// Secret mode applies to the line being typed and to later ones until cleared.
void le_set_secret(lineedit_t *le, bool secret);
// Feeds one byte. Writes the bytes to echo into echo (LE_ECHO_MAX bytes room)
// and their count into *echo_len.
le_result_t le_feed(lineedit_t *le, uint8_t c, char *echo, size_t *echo_len);

#ifdef __cplusplus
}
#endif
