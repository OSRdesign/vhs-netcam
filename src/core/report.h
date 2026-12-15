// Builds the console's machine-readable lines (pure C, tested on the PC).
//
// Every report is one line:  NC <kind> key=value key=value ...
// Values never hold spaces or '=' (they are replaced by '_'), so a reader can
// split on spaces and then on the first '='. (The F0 probe wrote "F0" instead of "NC".)
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define REP_LINE_MAX 400
#define REP_PREFIX "NC"

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool truncated;
} rep_t;

void rep_begin(rep_t *r, char *buf, size_t cap, const char *kind);
void rep_str(rep_t *r, const char *key, const char *val);
void rep_int(rep_t *r, const char *key, long long val);
// A fixed-point number with the given decimals (0..6).
void rep_fix(rep_t *r, const char *key, double val, int decimals);
// The finished line, without a newline.
const char *rep_line(const rep_t *r);

#ifdef __cplusplus
}
#endif
