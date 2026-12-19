// SPDX-License-Identifier: GPL-3.0-or-later
#include "portal.h"
#include "webserver.h"
#include "config.h"
#include "net.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_system.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string>
#include <map>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "portal";
static deskbot_cfg_t pcfg;

static std::string htmlEsc(const std::string &s) {
  std::string o;
  for (char c : s) {
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '"') o += "&quot;";
    else o.push_back(c);
  }
  return o;
}

static std::string urlDec(const std::string &s) {
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '+') o.push_back(' ');
    else if (s[i] == '%' && i + 2 < s.size()) {
      char hex[3] = {s[i + 1], s[i + 2], 0};
      o.push_back((char)strtol(hex, nullptr, 16));
      i += 2;
    } else o.push_back(s[i]);
  }
  return o;
}

static std::map<std::string, std::string> parseForm(const std::string &body) {
  std::map<std::string, std::string> m;
  size_t i = 0;
  while (i < body.size()) {
    size_t amp = body.find('&', i);
    if (amp == std::string::npos) amp = body.size();
    std::string kv = body.substr(i, amp - i);
    size_t eq = kv.find('=');
    if (eq != std::string::npos) m[urlDec(kv.substr(0, eq))] = urlDec(kv.substr(eq + 1));
    i = amp + 1;
  }
  return m;
}

static std::string gWhy, gNets;

static void dnsTask(void *) {
  int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s < 0) { vTaskDelete(nullptr); return; }
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(53);
  addr.sin_addr.s_addr = INADDR_ANY;
  if (bind(s, (sockaddr *)&addr, sizeof(addr)) != 0) {
    close(s);
    vTaskDelete(nullptr);
    return;
  }

  static uint8_t buf[512];
  for (;;) {
    sockaddr_in cli = {};
    socklen_t clen = sizeof(cli);
    int n = recvfrom(s, buf, sizeof(buf) - 16, 0, (sockaddr *)&cli, &clen);
    if (n < 12) continue;
    buf[2] = 0x81;
    buf[3] = 0x80;
    buf[6] = 0;
    buf[7] = 1;
    int qend = 12;
    bool valid = true;
    while (qend < n) {
      uint8_t lbl = buf[qend];
      if (lbl == 0) { qend++; break; }
      if (lbl >= 64 || qend + 1 + lbl >= n) { valid = false; break; }
      qend += 1 + lbl;
    }
    qend += 4;
    if (!valid || qend > n || qend + 16 > (int)sizeof(buf)) continue;
    uint8_t ans[16] = {0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x04, 192, 168, 4, 1};
    memcpy(buf + qend, ans, 16);
    sendto(s, buf, qend + 16, 0, (sockaddr *)&cli, clen);
  }
}

static esp_err_t onRoot(httpd_req_t *r) {
  config_load(&pcfg);
  std::string h =
    "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'><title>Deskbot</title>"
    "<style>body{background:#0e1114;color:#eceff3;font:16px system-ui;margin:0;padding:20px;max-width:480px;margin:auto}"
    "input,select,button{width:100%;box-sizing:border-box;font:inherit;padding:12px;margin:4px 0 12px;border-radius:12px;border:1px solid #262c33;background:#171b20;color:#eceff3}"
    "button{background:#4cc2a1;color:#06201a;font-weight:600;border:0}label{font-size:13px;color:#8b95a1}</style>"
    "<h2>Deskbot ESP-IDF Setup</h2>";
  if (!gWhy.empty()) {
    h += "<p style='background:#3a1d1d;border-radius:12px;padding:12px'>" + htmlEsc(gWhy) + "</p>";
  }
  h += "<form method=post action=/save>"
       "<label>WiFi (2.4 GHz)</label><input name=ssid list=n value=\"" + htmlEsc(pcfg.ssid) + "\"><datalist id=n>" + gNets + "</datalist>"
       "<label>Parola WiFi (" + std::string(pcfg.pass[0] ? "salvata: gol = pastreaza" : "NESALVATA") + ")</label><input name=pass type=password>"
       "<label>Cheie Groq (" + std::string(pcfg.groq_key[0] ? "salvata; - sterge" : "lipsa") + ")</label><input name=groq type=password placeholder='gsk_...'>"
       "<label>Cheie Gemini rezerva (" + std::string(pcfg.gemini_key[0] ? "salvata; - sterge" : "lipsa") + ")</label><input name=gemini type=password placeholder='AIza...'>"
       "<label>Activare microfon</label><select name=wake>"
       "<option value=0" + std::string(pcfg.wake == 0 ? " selected" : "") + ">Wake word \"Hi ESP\"</option>"
       "<option value=1" + std::string(pcfg.wake == 1 ? " selected" : "") + ">Buton BOOT (economiseste limita)</option>"
       "<option value=2" + std::string(pcfg.wake == 2 ? " selected" : "") + ">Mereu ascult</option></select>"
       "<label>MAC PC pentru Wake-on-LAN (optional)</label><input name=mac value=\"" + htmlEsc(pcfg.mac) + "\" placeholder='aa:bb:cc:dd:ee:ff'>"
       "<details><summary>Hardware / Pini (avansat)</summary>"
       "<label>Tip OLED</label><select name=sh1106><option value=0" + std::string(pcfg.sh1106 ? "" : " selected") + ">SSD1306</option><option value=1" + std::string(pcfg.sh1106 ? " selected" : "") + ">SH1106</option></select>"
       "<label>Camera rasturnata</label><select name=mirror><option value=0" + std::string(pcfg.mirror ? "" : " selected") + ">Nu</option><option value=1" + std::string(pcfg.mirror ? " selected" : "") + ">Da</option></select>"
       "<label>OLED SDA</label><input name=sda value=" + std::to_string(pcfg.sda) + ">"
       "<label>OLED SCL</label><input name=scl value=" + std::to_string(pcfg.scl) + ">"
       "<label>Mic SCK</label><input name=sck value=" + std::to_string(pcfg.sck) + ">"
       "<label>Mic WS</label><input name=ws value=" + std::to_string(pcfg.ws) + ">"
       "<label>Mic SD</label><input name=sd value=" + std::to_string(pcfg.sd) + ">"
       "<label>Pini LOW (masa suplimentara)</label><input name=lowpins value=\"" + htmlEsc(pcfg.low_pins) + "\">"
       "<label>Pini HIGH (3.3V suplimentar)</label><input name=highpins value=\"" + htmlEsc(pcfg.high_pins) + "\">"
       "<label>Camera (XCLK,SDA,SCL,D0..D7,VS,HR,PCLK)</label><input name=campins value=\"" + htmlEsc(pcfg.cam_pins) + "\">"
       "</details><button>Salveaza si testeaza WiFi</button></form><p style='font-size:12px;color:#8b95a1'>Dupa conectare, serverul web ramane activ permanent pe <code>http://&lt;IP&gt;</code> si <code>http://deskbot.local</code>. Licenta GNU GPL v3.0.</p>";
  httpd_resp_set_type(r, "text/html; charset=utf-8");
  httpd_resp_send(r, h.c_str(), h.size());
  return ESP_OK;
}

static esp_err_t onSave(httpd_req_t *r) {
  if (r->content_len <= 0 || r->content_len > 8192) {
    httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid body");
    return ESP_FAIL;
  }
  std::string body(r->content_len, '\0');
  int got = 0;
  while (got < r->content_len) {
    int n = httpd_req_recv(r, &body[got], r->content_len - got);
    if (n <= 0) break;
    got += n;
  }
  body.resize(got);
  auto f = parseForm(body);

  auto saveKey = [&](const char *k, const std::string &v) {
    if (v == "-") config_erase_key(k);
    else if (!v.empty()) config_set_str(k, v.c_str());
  };
  if (!f["ssid"].empty()) config_set_str("ssid", f["ssid"].c_str());
  if (!f["pass"].empty()) config_set_str("pass", f["pass"].c_str());
  saveKey("groqkey", f["groq"]);
  saveKey("geminikey", f["gemini"]);
  config_set_str("mac", f["mac"].c_str());
  if (f.count("wake"))   config_set_int("wake", atoi(f["wake"].c_str()));
  if (f.count("sh1106")) config_set_int("sh1106", atoi(f["sh1106"].c_str()));
  if (f.count("mirror")) config_set_int("mirror", atoi(f["mirror"].c_str()));
  const char *pinKeys[] = {"sda", "scl", "sck", "ws", "sd"};
  for (const char *k : pinKeys) {
    if (!f[k].empty()) config_set_int(k, atoi(f[k].c_str()));
  }
  config_set_str("lowpins", f["lowpins"].c_str());
  config_set_str("highpins", f["highpins"].c_str());
  if (!f["campins"].empty()) config_set_str("campins", f["campins"].c_str());
  config_load(&pcfg);

  const std::string head = "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
                           "<body style='background:#0e1114;color:#eceff3;font:18px system-ui;padding:30px'>";
  char why[128] = {0};
  httpd_resp_set_type(r, "text/html; charset=utf-8");
  if (!config_has_wifi(&pcfg)) {
    std::string m = head + "Lipseste numele WiFi. <a style=color:#4cc2a1 href=/>Inapoi</a>";
    httpd_resp_send(r, m.c_str(), m.size());
    return ESP_OK;
  }
  if (net_connect(pcfg.ssid, pcfg.pass, 15000, why, sizeof(why))) {
    char ipbuf[24];
    net_ip(ipbuf, sizeof(ipbuf));
    std::string m = head + "Conectat! IP: " + ipbuf + "<br>Repornesc...";
    httpd_resp_send(r, m.c_str(), m.size());
    vTaskDelay(pdMS_TO_TICKS(1200));
    esp_restart();
  } else {
    gWhy = why;
    std::string m = head + "<b>WiFi esuat:</b> " + htmlEsc(gWhy) + "<br><br>Setarile au fost salvate. <a style=color:#4cc2a1 href=/>Inapoi</a>";
    httpd_resp_send(r, m.c_str(), m.size());
  }
  return ESP_OK;
}

static esp_err_t on404(httpd_req_t *r, httpd_err_code_t) {
  httpd_resp_set_status(r, "302 Found");
  httpd_resp_set_hdr(r, "Location", "http://192.168.4.1/");
  httpd_resp_send(r, "", 0);
  return ESP_OK;
}

[[noreturn]] void portal_run(const std::string &why) {
  gWhy = why;
  webserver_stop();
  net_init();
  esp_wifi_disconnect();
  static bool apCreated = false;
  if (!apCreated) {
    esp_netif_create_default_wifi_ap();
    apCreated = true;
  }
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
  esp_wifi_set_max_tx_power(52);

  wifi_config_t ap = {};
  strcpy((char *)ap.ap.ssid, "Deskbot-Setup");
  ap.ap.ssid_len = (uint8_t)strlen("Deskbot-Setup");
  ap.ap.channel = 1;
  ap.ap.max_connection = 4;
  ap.ap.authmode = WIFI_AUTH_OPEN;
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));

  wifi_scan_config_t sc = {};
  if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
    uint16_t n = 15;
    wifi_ap_record_t recs[15];
    if (esp_wifi_scan_get_ap_records(&n, recs) == ESP_OK) {
      gNets.clear();
      for (int i = 0; i < n; i++) {
        gNets += "<option value=\"" + htmlEsc((const char *)recs[i].ssid) + "\">";
      }
    }
  }

  xTaskCreate(dnsTask, "dns", 4096, nullptr, 3, nullptr);
  httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
  hc.max_uri_handlers = 8;
  hc.stack_size = 10240;
  hc.lru_purge_enable = true;
  hc.max_open_sockets = 4;
  httpd_handle_t srv = nullptr;
  if (httpd_start(&srv, &hc) != ESP_OK) {
    ESP_LOGE(TAG, "httpd_start esuat in portal");
  } else {
    httpd_uri_t uRoot = {};
    uRoot.uri = "/";
    uRoot.method = HTTP_GET;
    uRoot.handler = onRoot;

    httpd_uri_t uSave = {};
    uSave.uri = "/save";
    uSave.method = HTTP_POST;
    uSave.handler = onSave;

    httpd_register_uri_handler(srv, &uRoot);
    httpd_register_uri_handler(srv, &uSave);
    httpd_register_err_handler(srv, HTTPD_404_NOT_FOUND, on404);
  }

  ESP_LOGI(TAG, "Portal activ: WiFi 'Deskbot-Setup' -> http://192.168.4.1");
  vTaskDelay(pdMS_TO_TICKS(300000));
  esp_restart();
}
