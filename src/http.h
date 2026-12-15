// The HTTP API on port 80 (see README.md and PROTOCOL.md). Every endpoint but
// "/" and POST /pair needs the token (Authorization: Bearer <token>, or
// ?t=<token> for plain viewers); only private (LAN) addresses are served, and
// failed attempts are limited to one a second.
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void http_start(void);
// Prints the addresses with the token (the console's "token show" and "info").
void http_print_urls(bool with_token);
// Ends a running stream or download.
void http_stop_all(void);

#ifdef __cplusplus
}
#endif
