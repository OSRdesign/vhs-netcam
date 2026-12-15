#include "jsonr.h"

#include <limits.h>
#include <string.h>

typedef struct {
    const char *p;
    const char *end;
    const char *err;
} rd_t;

static void skip_ws(rd_t *r)
{
    while (r->p < r->end && (*r->p == ' ' || *r->p == '\t' || *r->p == '\n' || *r->p == '\r')) {
        r->p++;
    }
}

static bool fail(rd_t *r, const char *why)
{
    if (!r->err) {
        r->err = why;
    }
    return false;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// Appends the UTF-8 form of code point cp.
static bool put_cp(char *out, size_t cap, size_t *n, unsigned cp)
{
    char tmp[4];
    size_t k;
    if (cp < 0x80) {
        tmp[0] = (char)cp;
        k = 1;
    } else if (cp < 0x800) {
        tmp[0] = (char)(0xc0 | (cp >> 6));
        tmp[1] = (char)(0x80 | (cp & 0x3f));
        k = 2;
    } else {
        tmp[0] = (char)(0xe0 | (cp >> 12));
        tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        tmp[2] = (char)(0x80 | (cp & 0x3f));
        k = 3;
    }
    if (*n + k >= cap) {
        return false;
    }
    memcpy(out + *n, tmp, k);
    *n += k;
    return true;
}

static bool read_string(rd_t *r, char *out, size_t cap)
{
    if (r->p >= r->end || *r->p != '"') {
        return fail(r, "string expected");
    }
    r->p++;
    size_t n = 0;
    while (r->p < r->end && *r->p != '"') {
        unsigned char c = (unsigned char)*r->p++;
        if (c < 0x20) {
            return fail(r, "control character in string");
        }
        if (c == '\\') {
            if (r->p >= r->end) {
                return fail(r, "bad escape");
            }
            char e = *r->p++;
            unsigned cp;
            switch (e) {
            case '"': cp = '"'; break;
            case '\\': cp = '\\'; break;
            case '/': cp = '/'; break;
            case 'b': cp = '\b'; break;
            case 'f': cp = '\f'; break;
            case 'n': cp = '\n'; break;
            case 'r': cp = '\r'; break;
            case 't': cp = '\t'; break;
            case 'u': {
                if (r->end - r->p < 4) {
                    return fail(r, "bad escape");
                }
                cp = 0;
                for (int i = 0; i < 4; i++) {
                    int h = hexval(r->p[i]);
                    if (h < 0) {
                        return fail(r, "bad escape");
                    }
                    cp = (cp << 4) | (unsigned)h;
                }
                r->p += 4;
                if (cp >= 0xd800 && cp <= 0xdfff) {
                    cp = '?';   // surrogate pairs are not needed here
                }
                break;
            }
            default:
                return fail(r, "bad escape");
            }
            if (!put_cp(out, cap, &n, cp)) {
                return fail(r, "string too long");
            }
            continue;
        }
        if (n + 1 >= cap) {
            return fail(r, "string too long");
        }
        out[n++] = (char)c;
    }
    if (r->p >= r->end) {
        return fail(r, "unterminated string");
    }
    r->p++;   // closing quote
    out[n] = '\0';
    return true;
}

static bool word(rd_t *r, const char *w)
{
    size_t n = strlen(w);
    if ((size_t)(r->end - r->p) >= n && memcmp(r->p, w, n) == 0) {
        r->p += n;
        return true;
    }
    return false;
}

static bool read_value(rd_t *r, jr_pair_t *pair)
{
    skip_ws(r);
    if (r->p >= r->end) {
        return fail(r, "value expected");
    }
    char c = *r->p;
    if (c == '"') {
        pair->kind = JR_STR;
        return read_string(r, pair->str, sizeof(pair->str));
    }
    if (c == '{' || c == '[') {
        return fail(r, "nested values are not accepted");
    }
    if (word(r, "true")) {
        pair->kind = JR_BOOL;
        pair->num = 1;
        return true;
    }
    if (word(r, "false")) {
        pair->kind = JR_BOOL;
        pair->num = 0;
        return true;
    }
    if (word(r, "null")) {
        pair->kind = JR_NULL;
        return true;
    }
    bool neg = false;
    if (c == '-') {
        neg = true;
        r->p++;
    }
    if (r->p >= r->end || *r->p < '0' || *r->p > '9') {
        return fail(r, "bad value");
    }
    long long v = 0;
    while (r->p < r->end && *r->p >= '0' && *r->p <= '9') {
        v = v * 10 + (*r->p - '0');
        if (v > (long long)LONG_MAX) {
            return fail(r, "number too big");
        }
        r->p++;
    }
    if (r->p < r->end && (*r->p == '.' || *r->p == 'e' || *r->p == 'E')) {
        return fail(r, "whole numbers only");
    }
    pair->kind = JR_NUM;
    pair->num = neg ? -(long)v : (long)v;
    return true;
}

int jr_parse_flat(const char *text, size_t len, jr_pair_t *pairs, int max, const char **err)
{
    rd_t r = {.p = text, .end = text + len, .err = NULL};
    int count = 0;
    skip_ws(&r);
    if (r.p >= r.end || *r.p != '{') {
        fail(&r, "object expected");
        goto bad;
    }
    r.p++;
    skip_ws(&r);
    if (r.p < r.end && *r.p == '}') {
        r.p++;
        goto tail;
    }
    for (;;) {
        if (count >= max) {
            fail(&r, "too many keys");
            goto bad;
        }
        jr_pair_t *pair = &pairs[count];
        memset(pair, 0, sizeof(*pair));
        skip_ws(&r);
        if (!read_string(&r, pair->key, sizeof(pair->key))) {
            goto bad;
        }
        skip_ws(&r);
        if (r.p >= r.end || *r.p != ':') {
            fail(&r, "':' expected");
            goto bad;
        }
        r.p++;
        if (!read_value(&r, pair)) {
            goto bad;
        }
        count++;
        skip_ws(&r);
        if (r.p < r.end && *r.p == ',') {
            r.p++;
            continue;
        }
        if (r.p < r.end && *r.p == '}') {
            r.p++;
            break;
        }
        fail(&r, "',' or '}' expected");
        goto bad;
    }
tail:
    skip_ws(&r);
    if (r.p != r.end) {
        fail(&r, "text after the object");
        goto bad;
    }
    return count;
bad:
    if (err) {
        *err = r.err ? r.err : "bad JSON";
    }
    return -1;
}
