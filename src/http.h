// The probe's HTTP server: /stream (MJPEG), /snapshot.jpg and /blast.
// Every request but "/" needs the per-boot token (?t=... or a Bearer header),
// and only private (LAN) addresses are served.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Called by the Wi-Fi code: starts the server once and prints the addresses.
void http_on_connected(void);
void http_on_disconnected(void);
// Prints the URLs with the token (the "info" command).
void http_print_urls(void);
// Ends a running stream or blast.
void http_stop_all(void);

#ifdef __cplusplus
}
#endif
