// A small JSON writer into a fixed buffer (pure C, tested on the PC).
//
// Keys are given with every value; pass NULL inside arrays and for the top
// value. Strings are escaped (quotes, backslash, control characters); UTF-8
// passes through. On overflow the writer stops and jw_done returns NULL.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define JW_MAX_DEPTH 8

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool overflow;
    int depth;
    bool first[JW_MAX_DEPTH];
} jw_t;

void jw_init(jw_t *w, char *buf, size_t cap);
void jw_obj(jw_t *w, const char *key);    // {
void jw_obj_end(jw_t *w);                 // }
void jw_arr(jw_t *w, const char *key);    // [
void jw_arr_end(jw_t *w);                 // ]
void jw_str(jw_t *w, const char *key, const char *val);   // NULL val: null
void jw_int(jw_t *w, const char *key, long long val);
// A number with the given decimals (0..6); NaN and infinities: null.
void jw_num(jw_t *w, const char *key, double val, int decimals);
void jw_bool(jw_t *w, const char *key, bool val);
void jw_null(jw_t *w, const char *key);
// The finished text, or NULL after an overflow or with an open object/array.
const char *jw_done(jw_t *w);

#ifdef __cplusplus
}
#endif
