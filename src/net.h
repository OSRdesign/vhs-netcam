// Wi-Fi station on the home network. The network name and password are typed
// over USB serial and kept in NVS; they are never printed or logged.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void net_init(void);
// Saves a network (replacing the stored one) and joins it.
bool net_save(const char *ssid, const char *password);
// Forgets the stored network and leaves it.
void net_forget(void);
bool net_has_network(void);
bool net_connected(void);
// The address as text ("-" when not connected).
const char *net_ip(void);
int net_rssi(void);         // 0 when not connected
int net_channel(void);      // 0 when not connected
// "none" (no power save, the default for the probe) or "min" (IDF's default).
bool net_set_power_save(const char *mode);
const char *net_power_save(void);

#ifdef __cplusplus
}
#endif
