// Reads a flat JSON object: {"key": value, ...} with numbers, true/false,
// null and strings as values (pure C, tested on the PC). Nested objects and
// arrays are refused: the control and settings bodies are flat.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define JR_KEY_MAX 32
#define JR_STR_MAX 72

typedef enum { JR_NUM, JR_BOOL, JR_NULL, JR_STR } jr_kind_t;

typedef struct {
    char key[JR_KEY_MAX];
    jr_kind_t kind;
    long num;               // JR_NUM (whole numbers only), JR_BOOL (0 / 1)
    char str[JR_STR_MAX];   // JR_STR, UTF-8
} jr_pair_t;

// Parses text (len bytes, need not be NUL-terminated) into at most max pairs.
// Returns the pair count, or -1 with *err set to a short reason.
int jr_parse_flat(const char *text, size_t len, jr_pair_t *pairs, int max, const char **err);

#ifdef __cplusplus
}
#endif
