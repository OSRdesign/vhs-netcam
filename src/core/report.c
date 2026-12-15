#include "report.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static void append(rep_t *r, const char *fmt, ...)
{
    if (r->truncated || r->cap == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(r->buf + r->len, r->cap - r->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= r->cap - r->len) {
        // Keep the line whole up to the last complete field.
        r->buf[r->len] = '\0';
        r->truncated = true;
        return;
    }
    r->len += (size_t)n;
}

void rep_begin(rep_t *r, char *buf, size_t cap, const char *kind)
{
    r->buf = buf;
    r->cap = cap;
    r->len = 0;
    r->truncated = false;
    if (cap > 0) {
        buf[0] = '\0';
    }
    append(r, REP_PREFIX " %s", kind);
}

void rep_str(rep_t *r, const char *key, const char *val)
{
    char clean[96];
    size_t n = 0;
    if (!val || !*val) {
        val = "-";
    }
    for (const char *p = val; *p && n < sizeof(clean) - 1; p++) {
        unsigned char c = (unsigned char)*p;
        clean[n++] = (c <= ' ' || c == '=' || c == 0x7f) ? '_' : (char)c;
    }
    clean[n] = '\0';
    append(r, " %s=%s", key, clean);
}

void rep_int(rep_t *r, const char *key, long long val)
{
    append(r, " %s=%lld", key, val);
}

void rep_fix(rep_t *r, const char *key, double val, int decimals)
{
    if (decimals < 0) {
        decimals = 0;
    }
    if (decimals > 6) {
        decimals = 6;
    }
    if (isnan(val) || isinf(val)) {
        append(r, " %s=-", key);
        return;
    }
    append(r, " %s=%.*f", key, decimals, val);
}

const char *rep_line(const rep_t *r)
{
    return r->buf;
}
