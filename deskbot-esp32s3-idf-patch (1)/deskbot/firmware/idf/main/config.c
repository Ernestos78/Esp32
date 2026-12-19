#include "config.h"
#include <string.h>
#include <stdlib.h>
#include "nvs.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "esp_log.h"

static const char *TAG = "cfg";
static const char *NS = "deskbot";

static void copy_str(char *dst, size_t cap, const char *src) {
  if (!cap) return;
  size_t n = src ? strlen(src) : 0;
  if (n >= cap) n = cap - 1;
  if (n > 0) memcpy(dst, src, n);
  dst[n] = '\0';
}

static void get_str(nvs_handle_t h, const char *key, char *out, size_t cap, const char *def) {
  size_t len = cap;
  if (nvs_get_str(h, key, out, &len) != ESP_OK) {
    copy_str(out, cap, def);
  }
}

static int get_int(nvs_handle_t h, const char *key, int def) {
  int32_t v = def;
  if (nvs_get_i32(h, key, &v) != ESP_OK) return def;
  return (int)v;
}

void config_load(deskbot_cfg_t *out) {
  memset(out, 0, sizeof(*out));
  copy_str(out->server, CFG_STR_MAX, "http://192.168.1.14:8000");
  copy_str(out->token, CFG_STR_MAX, "schimba-ma");
  copy_str(out->cam_pins, CFG_PINS_MAX, "15,4,5,11,9,8,10,12,18,17,16,6,7,13");
  copy_str(out->low_pins, CFG_PINS_MAX, "47,21");
  copy_str(out->high_pins, CFG_PINS_MAX, "3");
  out->sda = 41;
  out->scl = 42;
  out->sck = 1;
  out->ws = 2;
  out->sd = 14;
  out->wake = 0;
  out->sh1106 = 0;
  out->mirror = 0;

  nvs_handle_t h;
  if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
    ESP_LOGI(TAG, "no NVS config, using defaults");
    return;
  }
  get_str(h, "ssid", out->ssid, CFG_STR_MAX, "");
  get_str(h, "pass", out->pass, CFG_STR_MAX, "");
  get_str(h, "server", out->server, CFG_STR_MAX, "http://192.168.1.14:8000");
  get_str(h, "token", out->token, CFG_STR_MAX, "schimba-ma");
  get_str(h, "groqkey", out->groq_key, CFG_STR_MAX, "");
  get_str(h, "geminikey", out->gemini_key, CFG_STR_MAX, "");
  get_str(h, "mac", out->mac, sizeof(out->mac), "");
  get_str(h, "campins", out->cam_pins, CFG_PINS_MAX, "15,4,5,11,9,8,10,12,18,17,16,6,7,13");
  get_str(h, "lowpins", out->low_pins, CFG_PINS_MAX, "47,21");
  get_str(h, "highpins", out->high_pins, CFG_PINS_MAX, "3");
  out->sda = get_int(h, "sda", 41);
  out->scl = get_int(h, "scl", 42);
  out->sck = get_int(h, "sck", 1);
  out->ws = get_int(h, "ws", 2);
  out->sd = get_int(h, "sd", 14);
  out->wake = get_int(h, "wake", 0);
  out->sh1106 = get_int(h, "sh1106", 0);
  out->mirror = get_int(h, "mirror", 0);
  nvs_close(h);
  ESP_LOGI(TAG, "config loaded (ssid='%s', groq=%s, gemini=%s, wake=%d)",
           out->ssid, out->groq_key[0] ? "set" : "-", out->gemini_key[0] ? "set" : "-", out->wake);
}

bool config_set_str(const char *key, const char *val) {
  nvs_handle_t h;
  if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
  bool ok = (nvs_set_str(h, key, val) == ESP_OK) && (nvs_commit(h) == ESP_OK);
  nvs_close(h);
  return ok;
}

bool config_set_int(const char *key, int val) {
  nvs_handle_t h;
  if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
  bool ok = (nvs_set_i32(h, key, (int32_t)val) == ESP_OK) && (nvs_commit(h) == ESP_OK);
  nvs_close(h);
  return ok;
}

bool config_erase_key(const char *key) {
  nvs_handle_t h;
  if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
  nvs_erase_key(h, key);
  bool ok = (nvs_commit(h) == ESP_OK);
  nvs_close(h);
  return ok;
}

bool config_has_wifi(const deskbot_cfg_t *c) {
  return c->ssid[0] != '\0';
}

static void drive_list(const char *list, int level) {
  if (!list || !list[0]) return;
  char buf[CFG_PINS_MAX];
  copy_str(buf, sizeof(buf), list);
  char *p = buf;
  while (p && *p) {
    char *comma = strchr(p, ',');
    if (comma) *comma = '\0';
    while (*p == ' ') p++;
    if (*p) {
      int pin = atoi(p);
      if (pin < 1 || pin > 48 || (pin >= 26 && pin <= 37) || pin == 19 || pin == 20 || pin == 43 || pin == 44) {
        ESP_LOGW(TAG, "pin %d refuzat (flash/PSRAM/boot/USB/serial)", pin);
      } else {
        gpio_reset_pin((gpio_num_t)pin);
        gpio_set_direction((gpio_num_t)pin, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t)pin, level ? 1 : 0);
        ESP_LOGI(TAG, "GPIO %d = %s", pin, level ? "HIGH (3.3V)" : "LOW (GND)");
      }
    }
    p = comma ? (comma + 1) : NULL;
  }
}

void config_drive_pins(const deskbot_cfg_t *c) {
  drive_list(c->low_pins, 0);
  drive_list(c->high_pins, 1);
}
