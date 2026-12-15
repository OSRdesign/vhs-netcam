// Raw TCP send rate: to a listener on the deck ("tcp" command) or to an HTTP
// client (/blast).
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Sends one buffer; false when the peer is gone.
typedef bool (*np_send_fn)(void *ctx, const void *buf, size_t len);

// Sends filler bytes for secs seconds (or until *stop), with an
// "F0 <kind>_sec" line each second and an "F0 <kind>" line at the end.
void netperf_run(const char *kind, np_send_fn fn, void *ctx, int secs, volatile bool *stop);

// Connects to host:port (an IPv4 address) and sends for secs seconds in its
// own task. False when one already runs or the address is not valid.
bool netperf_tcp_start(const char *host, int port, int secs);
void netperf_stop(void);

#ifdef __cplusplus
}
#endif
