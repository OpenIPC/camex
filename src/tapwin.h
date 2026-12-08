/*
 *
 * Copyright (c) OpenIPC  https://openipc.org  MIT License
 *
 * tapwin.h — a TAP network's client on Windows: an adapter of the
 *            tap-windows6 driver (OpenVPN's, component tap0901), which the
 *            user installs; camex does not create or remove adapters
 *
 * The adapter is a NIC to Windows: it gets the MAC the server derived
 * (its "MAC" registry value, the driver's "MAC Address" property; the
 * adapter is restarted once when that changes), its address with netsh
 * as Wintun's, and its frames go through a reader thread to a loopback
 * UDP socket that the main select() loop watches, as Wintun's packets do.
 *
 */

#ifndef CAMEX_TAPWIN_H
#define CAMEX_TAPWIN_H

#ifdef _WIN32

#include <stddef.h>
#include <stdint.h>

/* Open the adapter named name (its connection name, as in Network
 * Connections; NULL or "" = the first free tap0901 adapter), with this
 * MAC and its link up. Its connection name goes to ifname (for netsh).
 * Returns the socket the frames come on, or -1 (logged). */
int tapwin_open(const char *name, const uint8_t mac[6], char *ifname,
                size_t ifname_size);

/* A frame to the adapter: 0, or -1 */
int tapwin_write(const uint8_t *frame, size_t len);

/* An adapter is open */
int tapwin_active(void);

/* Link down, the thread stopped, the adapter and the socket closed */
void tapwin_close(void);

#endif /* _WIN32 */

#endif /* CAMEX_TAPWIN_H */
