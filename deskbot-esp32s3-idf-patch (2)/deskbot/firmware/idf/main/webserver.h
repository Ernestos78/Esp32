// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include "config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  char ip[24];
  char mdns[48];
  char ssid[CFG_STR_MAX];
  char mood[20];
  char subtitle[160];
  int rssi;
  int wake_mode;
  bool cam_ok;
  bool mic_ok;
  bool listening;
  bool busy;
  bool away;
  bool moving;
  unsigned int free_heap;
  unsigned int free_psram;
  unsigned int uptime_s;
} deskbot_web_status_t;

typedef struct {
  void (*get_status)(deskbot_web_status_t *out);
  void (*set_mood)(const char *mood);
  void (*set_subtitle)(const char *text, const char *mood);
  void (*trigger_wake)(void);
  void (*trigger_show_ip)(void);
  void (*queue_chat)(const char *message);
} deskbot_web_hooks_t;

bool webserver_start(const deskbot_web_hooks_t *hooks);
void webserver_stop(void);
bool webserver_running(void);

#ifdef __cplusplus
}
#endif
