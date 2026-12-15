#include "jsonw.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static void put_raw(jw_t *w, const char *s, size_t n)
{
    if (w->overflow) {
        return;
    }
    if (w->len + n + 1 > w->cap) {
        w->overflow = true;
        return;
    }
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w->buf[w->len] = '\0';
}

static void put(jw_t *w, const char *s)
{
    put_raw(w, s, strlen(s));
}

static void put_escaped(jw_t *w, const char *s)
{
    put(w, "\"");
    for (const unsigned char *p = (const unsigned char *)s; *p && !w->overflow; p++) {
        char tmp[8];
        switch (*p) {
        case '"': put(w, "\\\""); break;
        case '\\': put(w, "\\\\"); break;
        case '\n': put(w, "\\n"); break;
        case '\r': put(w, "\\r"); break;
        case '\t': put(w, "\\t"); break;
        default:
            if (*p < 0x20 || *p == 0x7f) {
                snprintf(tmp, sizeof(tmp), "\\u%04x", *p);
                put(w, tmp);
            } else {
                put_raw(w, (const char *)p, 1);
            }
        }
    }
    put(w, "\"");
}

// The separator and the key before a value.
static void begin_value(jw_t *w, const char *key)
{
    if (w->depth > 0) {
        if (!w->first[w->depth - 1]) {
            put(w, ",");
        }
        w->first[w->depth - 1] = false;
    }
    if (key) {
        put_escaped(w, key);
        put(w, ":");
    }
}

void jw_init(jw_t *w, char *buf, size_t cap)
{
    w->buf = buf;
    w->cap = cap;
    w->len = 0;
    w->overflow = cap == 0;
    w->depth = 0;
    if (cap > 0) {
        buf[0] = '\0';
    }
}

static void open_(jw_t *w, const char *key, const char *c)
{
    begin_value(w, key);
    put(w, c);
    if (w->depth >= JW_MAX_DEPTH) {
        w->overflow = true;
        return;
    }
    w->first[w->depth++] = true;
}

static void close_(jw_t *w, const char *c)
{
    if (w->depth > 0) {
        w->depth--;
    }
    put(w, c);
}

void jw_obj(jw_t *w, const char *key)
{
    open_(w, key, "{");
}

void jw_obj_end(jw_t *w)
{
    close_(w, "}");
}

void jw_arr(jw_t *w, const char *key)
{
    open_(w, key, "[");
}

void jw_arr_end(jw_t *w)
{
    close_(w, "]");
}

void jw_str(jw_t *w, const char *key, const char *val)
{
    begin_value(w, key);
    if (val) {
        put_escaped(w, val);
    } else {
        put(w, "null");
    }
}

void jw_int(jw_t *w, const char *key, long long val)
{
    char tmp[24];
    snprintf(tmp, sizeof(tmp), "%lld", val);
    begin_value(w, key);
    put(w, tmp);
}

void jw_num(jw_t *w, const char *key, double val, int decimals)
{
    begin_value(w, key);
    if (isnan(val) || isinf(val)) {
        put(w, "null");
        return;
    }
    if (decimals < 0) {
        decimals = 0;
    } else if (decimals > 6) {
        decimals = 6;
    }
    char tmp[40];
    snprintf(tmp, sizeof(tmp), "%.*f", decimals, val);
    if (strcmp(tmp, "-0") == 0 || strncmp(tmp, "-0.", 3) == 0) {
        // "-0.0" reads oddly; a value that rounds to zero is written as zero.
        bool zero = true;
        for (const char *p = tmp + 1; *p; p++) {
            if (*p != '0' && *p != '.') {
                zero = false;
            }
        }
        if (zero) {
            memmove(tmp, tmp + 1, strlen(tmp));
        }
    }
    put(w, tmp);
}

void jw_bool(jw_t *w, const char *key, bool val)
{
    begin_value(w, key);
    put(w, val ? "true" : "false");
}

void jw_null(jw_t *w, const char *key)
{
    begin_value(w, key);
    put(w, "null");
}

const char *jw_done(jw_t *w)
{
    if (w->overflow || w->depth != 0) {
        return NULL;
    }
    return w->buf;
}
