#include "args.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const f0_size_t F0_SIZES[] = {
    {"QVGA", 320, 240},   {"VGA", 640, 480},    {"SVGA", 800, 600},
    {"XGA", 1024, 768},   {"HD", 1280, 720},    {"SXGA", 1280, 1024},
    {"UXGA", 1600, 1200}, {"FHD", 1920, 1080},  {"QXGA", 2048, 1536},
};
const int F0_SIZE_COUNT = (int)(sizeof(F0_SIZES) / sizeof(F0_SIZES[0]));

int args_split(char *line, char **argv, int max)
{
    int n = 0;
    char *p = line;
    while (*p && n < max) {
        while (*p == ' ' || *p == '\t') {
            *p++ = '\0';
        }
        if (!*p) {
            break;
        }
        argv[n++] = p;
        while (*p && *p != ' ' && *p != '\t') {
            p++;
        }
    }
    return n;
}

const char *args_get(int argc, char **argv, int from, const char *key)
{
    size_t klen = strlen(key);
    for (int i = from; i < argc; i++) {
        if (strncmp(argv[i], key, klen) == 0 && argv[i][klen] == '=') {
            return argv[i] + klen + 1;
        }
    }
    return NULL;
}

bool args_check_keys(int argc, char **argv, int from, const char *const *keys, const char **bad)
{
    for (int i = from; i < argc; i++) {
        const char *eq = strchr(argv[i], '=');
        bool known = false;
        if (eq) {
            size_t klen = (size_t)(eq - argv[i]);
            for (int k = 0; keys[k]; k++) {
                if (strlen(keys[k]) == klen && strncmp(argv[i], keys[k], klen) == 0) {
                    known = true;
                    break;
                }
            }
        }
        if (!known) {
            *bad = argv[i];
            return false;
        }
    }
    return true;
}

bool args_int(const char *s, long min, long max, long *out)
{
    if (!s || !*s) {
        return false;
    }
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < min || v > max) {
        return false;
    }
    *out = v;
    return true;
}

int args_int_list(const char *s, long min, long max, long *out, int max_items)
{
    if (!s || !*s) {
        return -1;
    }
    char item[24];
    int n = 0;
    const char *p = s;
    for (;;) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len == 0 || len >= sizeof(item) || n >= max_items) {
            return -1;
        }
        memcpy(item, p, len);
        item[len] = '\0';
        if (!args_int(item, min, max, &out[n])) {
            return -1;
        }
        n++;
        if (!comma) {
            return n;
        }
        p = comma + 1;
    }
}

static bool same_nocase(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == *b;
}

int f0_size_find(const char *s)
{
    if (!s) {
        return -1;
    }
    for (int i = 0; i < F0_SIZE_COUNT; i++) {
        if (same_nocase(s, F0_SIZES[i].name)) {
            return i;
        }
    }
    unsigned w = 0, h = 0;
    char tail = 0;
    if (sscanf(s, "%ux%u%c", &w, &h, &tail) == 2) {
        for (int i = 0; i < F0_SIZE_COUNT; i++) {
            if (F0_SIZES[i].w == w && F0_SIZES[i].h == h) {
                return i;
            }
        }
    }
    return -1;
}

int f0_size_list(const char *s, int *out, int max_items)
{
    if (!s || !*s) {
        return -1;
    }
    if (same_nocase(s, "all")) {
        int n = F0_SIZE_COUNT < max_items ? F0_SIZE_COUNT : max_items;
        for (int i = 0; i < n; i++) {
            out[i] = i;
        }
        return n;
    }
    char item[16];
    int n = 0;
    const char *p = s;
    for (;;) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len == 0 || len >= sizeof(item) || n >= max_items) {
            return -1;
        }
        memcpy(item, p, len);
        item[len] = '\0';
        int idx = f0_size_find(item);
        if (idx < 0) {
            return -1;
        }
        out[n++] = idx;
        if (!comma) {
            return n;
        }
        p = comma + 1;
    }
}
