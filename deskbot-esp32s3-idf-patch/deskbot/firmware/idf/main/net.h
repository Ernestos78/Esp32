// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void net_init(void);
bool net_connect(const char *ssid, const char *pass, int timeoutMs, char *why, size_t whyCap);
bool net_connected(void);
void net_ip(char *out, size_t cap);
int net_rssi(void);
void net_start_mdns(const char *hostname);
void net_start_sntp(void);
bool net_wait_time(int timeoutMs);
bool net_time(int *h, int *m, int *day, int *mon, int *wday);
bool net_wol(const char *mac);

#ifdef __cplusplus
}
#endif
