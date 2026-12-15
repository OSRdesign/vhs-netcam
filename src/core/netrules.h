// Small access rules for the probe's HTTP server (pure C, tested on the PC).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// True for RFC 1918 (10/8, 172.16/12, 192.168/16), link-local 169.254/16 and
// loopback 127/8. The address is in host byte order (a.b.c.d = a<<24 | ...).
bool ipv4_is_private(uint32_t addr);

// Compares two NUL-terminated strings in time that does not depend on where
// they differ. NULL never matches.
bool token_equal(const char *a, const char *b);

// Writes 2*len lowercase hex digits and a NUL into out (2*len+1 bytes).
void hex_encode(const uint8_t *bytes, size_t len, char *out);

#ifdef __cplusplus
}
#endif
