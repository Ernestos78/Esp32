// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>

#ifndef DESKBOT_WAKEWORD
#define DESKBOT_WAKEWORD 1
#endif

#define DESKBOT_LICENSE "GPL-3.0-or-later"
#define DESKBOT_HOSTNAME "deskbot"

#define OLED_I2C_HZ 400000
#define RATE 16000
#define MAX_SECONDS 8
#define CFG_STR_MAX 128
#define CFG_PINS_MAX 96

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  char ssid[CFG_STR_MAX];
  char pass[CFG_STR_MAX];
  char server[CFG_STR_MAX];
  char token[CFG_STR_MAX];
  char groq_key[CFG_STR_MAX];
  char gemini_key[CFG_STR_MAX];
  char mac[32];
  char cam_pins[CFG_PINS_MAX];
  char low_pins[CFG_PINS_MAX];
  char high_pins[CFG_PINS_MAX];
  int sda, scl;
  int sck, ws, sd;
  int wake;
  int sh1106;
  int mirror;
} deskbot_cfg_t;

void config_load(deskbot_cfg_t *out);
bool config_set_str(const char *key, const char *val);
bool config_set_int(const char *key, int val);
bool config_erase_key(const char *key);
bool config_has_wifi(const deskbot_cfg_t *c);
void config_drive_pins(const deskbot_cfg_t *c);

#ifdef __cplusplus
}
#endif
