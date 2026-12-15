// Command-line parsing for the console (pure C, tested on the PC).
//
// A command line is words separated by spaces; options are key=value words,
// lists are comma-separated: "sweep xclk=16,20 sizes=VGA,HD q=12 secs=5".
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ARGS_MAX 16

// Splits line in place (spaces and tabs) into at most ARGS_MAX words.
// Returns the word count.
int args_split(char *line, char **argv, int max);

// The value of "key=value" among argv[from..argc-1], or NULL when absent.
const char *args_get(int argc, char **argv, int from, const char *key);

// True when every word from argv[from] on is a known "key=value" option;
// otherwise *bad is set to the first word that is not.
bool args_check_keys(int argc, char **argv, int from, const char *const *keys, const char **bad);

// Parses a whole decimal integer within [min, max].
bool args_int(const char *s, long min, long max, long *out);

// Parses "a,b,c" integers within [min, max]. Returns the count, or -1 on a bad
// item or more than max_items items.
int args_int_list(const char *s, long min, long max, long *out, int max_items);

// Picture sizes the probe knows. The camera code maps each index to the
// esp32-camera framesize with the same name.
typedef struct {
    const char *name;
    uint16_t w;
    uint16_t h;
} f0_size_t;

extern const f0_size_t F0_SIZES[];
extern const int F0_SIZE_COUNT;

// Finds "HD", "hd" or "1280x720". Returns the index or -1.
int f0_size_find(const char *s);

// Parses "VGA,HD" or "all". Returns the count, or -1 on an unknown size.
int f0_size_list(const char *s, int *out, int max_items);

#ifdef __cplusplus
}
#endif
