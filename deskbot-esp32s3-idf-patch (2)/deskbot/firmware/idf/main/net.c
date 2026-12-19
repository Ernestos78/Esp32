// SPDX-License-Identifier: GPL-3.0-or-later
#include "net.h"
#include "config.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_log.h"
#include "mdns.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "lwip/sockets.h"
#include <time.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "net";
static EventGroupHandle_t eg = NULL;
static const int GOT_IP = BIT0;
static const int FAILED = BIT1;
static volatile int lastReason = 0;
static volatile bool connected = false;
static esp_ip4_addr_t ipAddr = {0};
static bool inited = false;
static bool wantRetry = false;
static bool sntpStarted = false;
static bool mdnsStarted = false;

static void copy_str(char *dst, size_t cap, const char *src) {
  if (!cap) return;
  size_t n = src ? strlen(src) : 0;
  if (n >= cap) n = cap - 1;
  if (n > 0) memcpy(dst, src, n);
  dst[n] = '\0';
}

static void onEvent(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void)arg;
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    connected = false;
    wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
    lastReason = d ? d->reason : 0;
    if (wantRetry) esp_wifi_connect();
    else if (eg) xEventGroupSetBits(eg, FAILED);
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *d = (ip_event_got_ip_t *)data;
    ipAddr = d->ip_info.ip;
    connected = true;
    wantRetry = true;
    if (eg) xEventGroupSetBits(eg, GOT_IP);
  }
}

void net_init(void) {
  if (inited) return;
  inited = true;
  eg = xEventGroupCreate();
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_t *sta = esp_netif_create_default_wifi_sta();
  if (sta) esp_netif_set_hostname(sta, DESKBOT_HOSTNAME);
  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, onEvent, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, onEvent, NULL));
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_start());
  esp_wifi_set_max_tx_power(52);
  esp_wifi_set_ps(WIFI_PS_NONE);
}

static void reason_str(int r, char *out, size_t cap) {
  switch (r) {
    case WIFI_REASON_NO_AP_FOUND:
      copy_str(out, cap, "reteaua nu e vazuta (nume gresit sau e 5 GHz)");
      break;
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
      copy_str(out, cap, "parola WiFi gresita");
      break;
    default:
      snprintf(out, cap, "eroare WiFi (%d)", r);
      break;
  }
}

bool net_connect(const char *ssid, const char *pass, int timeoutMs, char *why, size_t whyCap) {
  net_init();
  wantRetry = false;
  connected = false;
  lastReason = 0;
  xEventGroupClearBits(eg, GOT_IP | FAILED);
  esp_wifi_disconnect();
  wifi_config_t wc;
  memset(&wc, 0, sizeof(wc));
  copy_str((char *)wc.sta.ssid, sizeof(wc.sta.ssid), ssid ? ssid : "");
  copy_str((char *)wc.sta.password, sizeof(wc.sta.password), pass ? pass : "");
  wc.sta.threshold.authmode = (pass && pass[0]) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
  wifi_mode_t curMode = WIFI_MODE_STA;
  esp_wifi_get_mode(&curMode);
  if (curMode == WIFI_MODE_AP) esp_wifi_set_mode(WIFI_MODE_APSTA);
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
  esp_wifi_connect();
  EventBits_t b = xEventGroupWaitBits(eg, GOT_IP | FAILED, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeoutMs));
  if (b & GOT_IP) {
    if (why && whyCap) why[0] = '\0';
    char ipbuf[20];
    net_ip(ipbuf, sizeof(ipbuf));
    ESP_LOGI(TAG, "Conectat, IP: %s (http://%s.local)", ipbuf, DESKBOT_HOSTNAME);
    return true;
  }
  if (why && whyCap) {
    if (lastReason) reason_str(lastReason, why, whyCap);
    else copy_str(why, whyCap, "timeout la conectare (verifica 2.4 GHz)");
    ESP_LOGW(TAG, "WiFi esuat: %s", why);
  }
  return false;
}

bool net_connected(void) { return connected; }

void net_ip(char *out, size_t cap) {
  snprintf(out, cap, IPSTR, IP2STR(&ipAddr));
}

int net_rssi(void) {
  if (!connected) return 0;
  wifi_ap_record_t ap;
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) return ap.rssi;
  return 0;
}

void net_start_mdns(const char *hostname) {
  if (mdnsStarted) return;
  const char *hn = (hostname && hostname[0]) ? hostname : DESKBOT_HOSTNAME;
  esp_err_t err = mdns_init();
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "mDNS init esuat: %s", esp_err_to_name(err));
    return;
  }
  mdns_hostname_set(hn);
  mdns_instance_name_set("Deskbot ESP32-S3");
  mdns_txt_item_t txt[2] = {
    {"path", "/"},
    {"license", DESKBOT_LICENSE},
  };
  mdns_service_add("Deskbot Web", "_http", "_tcp", 80, txt, 2);
  mdnsStarted = true;
  ESP_LOGI(TAG, "mDNS activ: http://%s.local", hn);
}

void net_start_sntp(void) {
  if (sntpStarted) return;
  sntpStarted = true;
  setenv("TZ", "EET-2EEST,M3.5.0/3,M10.5.0/4", 1);
  tzset();
  esp_sntp_config_t sc = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
  esp_netif_sntp_init(&sc);
}

bool net_wait_time(int timeoutMs) {
  time_t now = time(NULL);
  if (now > 1700000000) return true;
  esp_netif_sntp_sync_wait(pdMS_TO_TICKS(timeoutMs));
  return time(NULL) > 1700000000;
}

bool net_time(int *h, int *m, int *day, int *mon, int *wday) {
  time_t now = time(NULL);
  if (now < 1700000000) return false;
  struct tm tm;
  localtime_r(&now, &tm);
  if (h) *h = tm.tm_hour;
  if (m) *m = tm.tm_min;
  if (day) *day = tm.tm_mday;
  if (mon) *mon = tm.tm_mon + 1;
  if (wday) *wday = tm.tm_wday;
  return true;
}

bool net_wol(const char *mac) {
  if (!mac) return false;
  uint8_t m[6];
  int cnt = 0, hi = -1;
  for (const char *p = mac; *p; p++) {
    char c = *p;
    int v = -1;
    if (c >= '0' && c <= '9') v = c - '0';
    else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
    if (v < 0) continue;
    if (hi < 0) hi = v;
    else { if (cnt < 6) m[cnt++] = (uint8_t)((hi << 4) | v); hi = -1; }
  }
  if (cnt != 6) return false;
  uint8_t pkt[102];
  memset(pkt, 0xFF, 6);
  for (int i = 0; i < 16; i++) memcpy(pkt + 6 + i * 6, m, 6);
  int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s < 0) return false;
  int bc = 1;
  setsockopt(s, SOL_SOCKET, SO_BROADCAST, &bc, sizeof(bc));
  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_port = htons(9);
  dst.sin_addr.s_addr = INADDR_BROADCAST;
  sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst));
  close(s);
  return true;
}
