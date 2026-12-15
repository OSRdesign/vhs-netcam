#include "lineedit.h"

#include <string.h>

void le_init(lineedit_t *le)
{
    memset(le, 0, sizeof(*le));
}

void le_set_secret(lineedit_t *le, bool secret)
{
    le->secret = secret;
}

static void start_new_line(lineedit_t *le)
{
    le->len = 0;
    le->buf[0] = '\0';
    le->overflow = false;
    le->done = false;
}

le_result_t le_feed(lineedit_t *le, uint8_t c, char *echo, size_t *echo_len)
{
    *echo_len = 0;

    // A LF right after a CR belongs to the same line end (and must not clear
    // the line just handed out).
    if (c == '\n' && le->last_cr) {
        le->last_cr = false;
        return LE_NONE;
    }
    le->last_cr = (c == '\r');

    if (le->done) {
        start_new_line(le);
    }

    // Escape sequences (arrow keys and the like) are dropped whole.
    if (le->esc == 1) {
        le->esc = (c == '[') ? 2 : 0;
        return LE_NONE;
    }
    if (le->esc == 2) {
        if (c >= 0x40 && c <= 0x7e) {
            le->esc = 0;
        }
        return LE_NONE;
    }
    if (c == 0x1b) {
        le->esc = 1;
        return LE_NONE;
    }

    if (c == '\r' || c == '\n') {
        le->buf[le->len] = '\0';
        le->done = true;
        echo[0] = '\r';
        echo[1] = '\n';
        *echo_len = 2;
        return LE_LINE;
    }
    if (c == 0x03) {  // Ctrl-C
        start_new_line(le);
        le->done = true;
        memcpy(echo, "^C\r\n", 4);
        *echo_len = 4;
        return LE_CANCEL;
    }
    if (c == 0x08 || c == 0x7f) {  // backspace, DEL
        if (le->len > 0) {
            le->len--;
            le->buf[le->len] = '\0';
            if (!le->secret) {
                memcpy(echo, "\b \b", 3);
                *echo_len = 3;
            }
        }
        return LE_NONE;
    }
    if (c < 0x20) {  // other control bytes: ignored
        return LE_NONE;
    }
    // Printable ASCII and UTF-8 bytes (a network name may hold them).
    if (le->len >= LE_MAX) {
        le->overflow = true;
        return LE_NONE;
    }
    le->buf[le->len++] = (char)c;
    le->buf[le->len] = '\0';
    if (!le->secret) {
        echo[0] = (char)c;
        *echo_len = 1;
    }
    return LE_NONE;
}
