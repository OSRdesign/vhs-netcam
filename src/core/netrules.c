#include "netrules.h"

#include <string.h>

bool ipv4_is_private(uint32_t a)
{
    uint8_t b0 = (uint8_t)(a >> 24);
    uint8_t b1 = (uint8_t)(a >> 16);
    if (b0 == 10 || b0 == 127) {
        return true;
    }
    if (b0 == 172 && b1 >= 16 && b1 <= 31) {
        return true;
    }
    if (b0 == 192 && b1 == 168) {
        return true;
    }
    if (b0 == 169 && b1 == 254) {
        return true;
    }
    return false;
}

bool token_equal(const char *a, const char *b)
{
    if (!a || !b) {
        return false;
    }
    size_t la = strlen(a);
    size_t lb = strlen(b);
    unsigned char diff = (unsigned char)(la != lb);
    // Walk the expected length (b) whatever a is.
    for (size_t i = 0; i < lb; i++) {
        unsigned char ca = i < la ? (unsigned char)a[i] : 0;
        diff |= (unsigned char)(ca ^ (unsigned char)b[i]);
    }
    return diff == 0 && lb > 0;
}

void hex_encode(const uint8_t *bytes, size_t len, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 0x0f];
    }
    out[2 * len] = '\0';
}
