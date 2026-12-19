// SPDX-License-Identifier: GPL-3.0-or-later
#include <string>
#include <vector>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "nvs_flash.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_log.h"

#include "config.h"
#include "gfx.h"
#include "eyes.h"
#include "textutil.h"
#include "display.h"
#include "audio.h"
#include "net.h"
#include "portal.h"
#include "webserver.h"
#include "freertos/semphr.h"
#include "ai.h"
#include "cam.h"

static const char *TAG = "deskbot";
#define BOOT_GPIO GPIO_NUM_0

static deskbot_cfg_t cfg;
static Gfx gfx;
static Eyes<Gfx> eyes(gfx, 7);

static int16_t *pcm = nullptr;
static int maxSamples = RATE * MAX_SECONDS;
static float noiseFloor = 400.0f;

static volatile bool micListening = false;
static volatile bool utterReady = false;
static volatile int  utterN = 0;
static volatile int64_t bootListenUntil = 0;

static volatile bool askBusy = false, askDone = false, askFailed = false;
static std::string shownText, mood = "neutral";
static std::vector<std::string> subLines;
static size_t subPage = 0;
static int64_t subT = 0;
static bool subOn = false;
static int64_t greetUntil = 0;
static int64_t waveCooldown = 0;
static std::string activeFace = "neutral";
static bool gCamReady = false;
static bool gMicReady = false;
static SemaphoreHandle_t stateMux = nullptr;
static SemaphoreHandle_t askSem = nullptr;
static bool askWorkerReady = false;
static volatile bool askIsVoice = false;
static volatile int askVoiceSamples = 0;
static std::string askTextReq;
static std::string webMoodReq, webSubReq, webSubMood, webChatReq;
static volatile bool webWakeReq = false, webShowIpReq = false;

static int64_t nowMs() { return esp_timer_get_time() / 1000; }

static void showStatus(const char *a, const char *b = "", const char *c = "") {
  ESP_LOGI(TAG, "[status] %s | %s | %s", a, b, c);
  if (!display_ok()) return;
  gfx.clear();
  gfx.text(0, 6, a);
  gfx.text(0, 20, b);
  gfx.text(0, 34, c);
  display_flush(gfx.fb, true);
}

static void setSubtitle(const std::string &raw) {
  subLines = wrap_lines(raw, 21);
  subPage = 0;
  subT = nowMs();
  subOn = !subLines.empty();
}

static void drawSubtitle(int64_t now) {
  if (!subOn) { eyes.setCompact(false); return; }
  eyes.setCompact(true);
  if (now - subT > 4000) {
    subT = now;
    subPage++;
    if (subPage * 2 >= subLines.size()) { subOn = false; return; }
  }
  for (int l = 0; l < 2 && subPage * 2 + l < subLines.size(); l++) {
    const std::string &ln = subLines[subPage * 2 + l];
    int x = (128 - (int)ln.size() * 6) / 2;
    if (x < 0) x = 0;
    gfx.text(x, 47 + l * 9, ln.c_str());
  }
  if ((subPage + 1) * 2 < subLines.size()) { gfx.color(1); gfx.px(126, 62); }
}

static bool bootHeld(int ms) {
  if (gpio_get_level(BOOT_GPIO) != 0) return false;
  int64_t t0 = nowMs();
  while (gpio_get_level(BOOT_GPIO) == 0) {
    if (nowMs() - t0 > ms) return true;
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  return false;
}

static void micTask(void *) {
  int chunk = wake_chunk();
  size_t wbytes = (size_t)chunk * sizeof(int16_t);
  size_t alignBytes = (wbytes + 15u) & ~15u;
  int16_t *wbuf = (int16_t *)heap_caps_aligned_alloc(16, alignBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!wbuf) wbuf = (int16_t *)heap_caps_aligned_alloc(16, alignBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!wbuf) wbuf = (int16_t *)malloc(wbytes);
  bool resume = true;

  for (;;) {
    if (!wbuf || !pcm) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
    if (askBusy || utterReady) { vTaskDelay(pdMS_TO_TICKS(20)); resume = true; continue; }

    int64_t now = nowMs();
    if (now < bootListenUntil) {
      bootListenUntil = 0;
      micListening = true;
      int n = audio_record(pcm, maxSamples, 2500, &noiseFloor);
      micListening = false;
      if (n > RATE / 3) { utterN = n; utterReady = true; }
      resume = true;
      continue;
    }

    if (cfg.wake == 1) {
      vTaskDelay(pdMS_TO_TICKS(20));
      resume = true;
      continue;
    }

    if (cfg.wake == 0) {
      if (resume) { for (int i = 0; i < 3; i++) audio_read(wbuf, chunk); resume = false; }
      float lvl = audio_read(wbuf, chunk);
      if (lvl < 0) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
      noiseFloor += (lvl - noiseFloor) * 0.01f;
      if (wake_detect(wbuf)) {
        ESP_LOGI(TAG, "Wake word 'Hi ESP' detectat!");
        micListening = true;
        int n = audio_record(pcm, maxSamples, 2500, &noiseFloor);
        micListening = false;
        if (n > RATE / 3) { utterN = n; utterReady = true; }
        resume = true;
      }
      vTaskDelay(1);
      continue;
    }

    int n = audio_record(pcm, maxSamples, 2000, &noiseFloor);
    if (n > RATE / 3) { utterN = n; utterReady = true; }
  }
}

static bool handleLocalCmd(const std::string &heard, std::string &outText, std::string &outMood) {
  std::string n = norm_text(heard);

  if (n.find("trezeste pc") != std::string::npos || n.find("porneste pc") != std::string::npos ||
      n.find("wake pc") != std::string::npos) {
    if (net_wol(cfg.mac)) { outText = "Trezesc PC-ul."; outMood = "happy"; }
    else                   { outText = "Nu am MAC-ul setat."; outMood = "sad"; }
    return true;
  }

  if (n.find("care e ip") != std::string::npos || n.find("adresa ip") != std::string::npos ||
      n.find("ce ip") != std::string::npos || n.find("ce retea") != std::string::npos) {
    char ipbuf[24] = {0};
    net_ip(ipbuf, sizeof(ipbuf));
    outText = std::string("IP: ") + ipbuf + " (" DESKBOT_HOSTNAME ".local)";
    outMood = "happy";
    return true;
  }

  if (n.find("cat e ceasul") != std::string::npos || n.find("ce ora") != std::string::npos) {
    int h = 0, m = 0;
    if (net_time(&h, &m, nullptr, nullptr, nullptr)) {
      char buf[32];
      snprintf(buf, sizeof(buf), "Este ora %02d:%02d.", h, m);
      outText = buf; outMood = "neutral";
    } else {
      outText = "Nu stiu inca ora."; outMood = "sad";
    }
    return true;
  }

  bool isVision = n.find("ce vezi") != std::string::npos || n.find("ce e asta") != std::string::npos ||
                  n.find("ce este asta") != std::string::npos || n.find("ce i asta") != std::string::npos ||
                  n.find("what is this") != std::string::npos || n.find("what do you see") != std::string::npos;
  bool isRead   = n.find("citeste asta") != std::string::npos || n.find("read this") != std::string::npos;
  if (isVision || isRead) {
    if (!cam_ok()) { outText = "Nu am camera."; outMood = "sad"; return true; }
    uint8_t *jpg = nullptr; size_t len = 0;
    if (!cam_photo(&jpg, &len)) { outText = "Poza a esuat."; outMood = "sad"; return true; }
    std::string raw, err;
    const char *q = isRead ? "Citeste exact textul din imagine si spune-l pe scurt."
                           : "Descrie ce se vede in imagine; daca e o piesa electronica, rezistor sau cip, zi ce este si citeste valoarea/inscriptiile.";
    bool ok = ai_vision(&cfg, jpg, len, q, raw, err);
    free(jpg);
    if (!ok) { outText = err; outMood = "sad"; askFailed = true; }
    else     { parse_mood_reply(raw, outMood, outText); }
    return true;
  }
  return false;
}

static void setMoodAndText(const std::string &newText, const std::string &newMood) {
  if (stateMux && xSemaphoreTake(stateMux, pdMS_TO_TICKS(50)) == pdTRUE) {
    shownText = newText;
    mood = newMood;
    xSemaphoreGive(stateMux);
  } else {
    shownText = newText;
    mood = newMood;
  }
}

static void processAskText(const std::string &heard) {
  std::string outText, outMood, err;
  askFailed = false;
  if (heard.empty()) return;
  if (handleLocalCmd(heard, outText, outMood)) {
    setMoodAndText(outText, outMood);
    return;
  }
  std::string raw;
  if (!ai_chat(&cfg, heard, raw, err)) {
    askFailed = true;
    setMoodAndText(err, "sad");
  } else {
    parse_mood_reply(raw, outMood, outText);
    setMoodAndText(outText, outMood);
  }
}

static void webGetStatus(deskbot_web_status_t *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  net_ip(out->ip, sizeof(out->ip));
  snprintf(out->mdns, sizeof(out->mdns), "%s.local", DESKBOT_HOSTNAME);
  snprintf(out->ssid, sizeof(out->ssid), "%s", cfg.ssid);
  if (stateMux && xSemaphoreTake(stateMux, pdMS_TO_TICKS(20)) == pdTRUE) {
    snprintf(out->mood, sizeof(out->mood), "%s", activeFace.c_str());
    snprintf(out->subtitle, sizeof(out->subtitle), "%s", shownText.c_str());
    xSemaphoreGive(stateMux);
  }
  out->rssi = net_rssi();
  out->wake_mode = cfg.wake;
  out->cam_ok = gCamReady;
  out->mic_ok = gMicReady;
  out->listening = micListening;
  out->busy = askBusy;
  deskbot_presence_t pr = cam_presence();
  out->away = pr.away;
  out->moving = pr.moving;
  out->pres_ok = pr.ok;
  out->pres_diff = pr.diff;
  out->pres_frames = (unsigned int)pr.frames;
  out->pres_x = pr.x;
  out->pres_y = pr.y;
  out->free_heap = (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  out->total_heap = (unsigned int)heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
  out->min_heap = (unsigned int)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
  out->largest_heap = (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  out->free_psram = (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  out->total_psram = (unsigned int)heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
  out->min_psram = (unsigned int)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
  out->largest_psram = (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
  out->uptime_s = (unsigned int)(nowMs() / 1000);
  out->reset_reason = (int)esp_reset_reason();
  out->sh1106 = (cfg.sh1106 != 0);
  out->mirror = (cfg.mirror != 0);
  out->sub_on = subOn;
  out->ask_worker_ok = askWorkerReady;
  out->has_groq = (cfg.groq_key[0] != '\0');
  out->has_gemini = (cfg.gemini_key[0] != '\0');
  out->has_mac = (cfg.mac[0] != '\0');
}

static void webSetMood(const char *m) {
  if (!m || !stateMux) return;
  if (xSemaphoreTake(stateMux, pdMS_TO_TICKS(50)) == pdTRUE) {
    webMoodReq = m;
    xSemaphoreGive(stateMux);
  }
}

static void webSetSubtitle(const char *text, const char *m) {
  if (!stateMux) return;
  if (xSemaphoreTake(stateMux, pdMS_TO_TICKS(50)) == pdTRUE) {
    webSubReq = text ? text : "";
    webSubMood = (m && m[0]) ? m : "happy";
    xSemaphoreGive(stateMux);
  }
}

static void webTriggerWake(void) { webWakeReq = true; }
static void webTriggerShowIp(void) { webShowIpReq = true; }

static void webQueueChat(const char *message) {
  if (!message || !stateMux) return;
  if (xSemaphoreTake(stateMux, pdMS_TO_TICKS(50)) == pdTRUE) {
    webChatReq = message;
    xSemaphoreGive(stateMux);
  }
}

static void processAskVoice(int n) {
  std::string heard, outText, outMood, err;
  askFailed = false;

  if (!ai_stt(&cfg, pcm, n, heard, err)) {
    askFailed = true;
    setMoodAndText(err, "sad");
    return;
  }
  ESP_LOGI(TAG, "Auzit: %s", heard.c_str());

  std::string low = norm_text(heard);
  if (low.size() < 2 || low.find("vizionare") != std::string::npos || low.find("subtitr") != std::string::npos) {
    setMoodAndText("", "neutral");
    return;
  }

  if (handleLocalCmd(heard, outText, outMood)) {
    setMoodAndText(outText, outMood);
    return;
  }

  std::string raw;
  if (!ai_chat(&cfg, heard, raw, err)) {
    askFailed = true;
    setMoodAndText(err, "sad");
  } else {
    parse_mood_reply(raw, outMood, outText);
    setMoodAndText(outText, outMood);
  }
}

static void askWorker(void *) {
  for (;;) {
    if (xSemaphoreTake(askSem, portMAX_DELAY) != pdTRUE) continue;
    if (askIsVoice) {
      int n = askVoiceSamples;
      processAskVoice(n);
    } else {
      std::string msg;
      if (stateMux && xSemaphoreTake(stateMux, pdMS_TO_TICKS(50)) == pdTRUE) {
        msg = askTextReq;
        askTextReq.clear();
        xSemaphoreGive(stateMux);
      }
      processAskText(msg);
    }
    askDone = true;
  }
}

extern "C" void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ESP_ERROR_CHECK(nvs_flash_init());
  }

  gpio_reset_pin(BOOT_GPIO);
  gpio_set_direction(BOOT_GPIO, GPIO_MODE_INPUT);
  gpio_set_pull_mode(BOOT_GPIO, GPIO_PULLUP_ONLY);

  stateMux = xSemaphoreCreateMutex();
  askSem = xSemaphoreCreateBinary();
  if (askSem) {
    if (xTaskCreate(askWorker, "ask", 16384, nullptr, 1, nullptr) == pdPASS ||
        xTaskCreate(askWorker, "ask", 12288, nullptr, 1, nullptr) == pdPASS) {
      askWorkerReady = true;
    } else {
      ESP_LOGE(TAG, "Nu pot porni askWorker!");
    }
  }
  ESP_LOGI(TAG, "PSRAM: %u bytes | internal free: %u bytes | askWorker=%d",
           (unsigned)esp_psram_get_size(),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           askWorkerReady ? 1 : 0);
  config_load(&cfg);
  config_drive_pins(&cfg);
  vTaskDelay(pdMS_TO_TICKS(50));

  display_init(cfg.sda, cfg.scl, cfg.sh1106 != 0);
  showStatus("Deskbot ESP-IDF", "BOOT 3s = setup");
  vTaskDelay(pdMS_TO_TICKS(1500));
  if (bootHeld(3000)) portal_run("Setup (BOOT)");

  pcm = (int16_t *)heap_caps_malloc((size_t)maxSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!pcm) {
    maxSamples = RATE * 2;
    pcm = (int16_t *)malloc((size_t)maxSamples * sizeof(int16_t));
  }

  bool camReady = deskbot_cam_init(cfg.cam_pins);
  gCamReady = camReady;
  if (camReady) {
    int32_t vf = cfg.mirror ? 1 : 0;
    int32_t hm = cfg.mirror ? 1 : 0;
    nvs_handle_t nh;
    if (nvs_open("deskbot", NVS_READONLY, &nh) == ESP_OK) {
      nvs_get_i32(nh, "cam_vf", &vf);
      nvs_get_i32(nh, "cam_hm", &hm);
      nvs_close(nh);
    }
    cam_set_flip(vf != 0, hm != 0);
  } else {
    showStatus("Camera oprita", "(merge si fara)");
  }

  bool micReady = audio_init(cfg.sck, cfg.ws, cfg.sd);
  gMicReady = micReady;
  if (!micReady) showStatus("Eroare microfon", "verifica pinii");

  if (micReady && cfg.wake == 0) {
    if (!wake_init()) {
      cfg.wake = 1;
      showStatus("Hi ESP indisponibil", "Folosesc buton BOOT");
      vTaskDelay(pdMS_TO_TICKS(1500));
    }
  }

  if (!config_has_wifi(&cfg)) portal_run("Nu e WiFi setat");
  showStatus("Conectare WiFi...", cfg.ssid);

  char why[128] = {0};
  if (!net_connect(cfg.ssid, cfg.pass, 15000, why, sizeof(why)) &&
      !net_connect(cfg.ssid, cfg.pass, 15000, why, sizeof(why))) {
    showStatus("WiFi nu merge", why);
    vTaskDelay(pdMS_TO_TICKS(2500));
    portal_run(why);
  }

  net_start_sntp();
  net_start_mdns(DESKBOT_HOSTNAME);
  deskbot_web_hooks_t webHooks = {
    webGetStatus,
    webSetMood,
    webSetSubtitle,
    webTriggerWake,
    webTriggerShowIp,
    webQueueChat,
  };
  webserver_start(&webHooks);
  char ipbuf[24] = {0};
  net_ip(ipbuf, sizeof(ipbuf));
  showStatus("Web server activ!", ipbuf, "http://" DESKBOT_HOSTNAME ".local");
  vTaskDelay(pdMS_TO_TICKS(2200));

  if (micReady) {
    int16_t tmp[320];
    for (int i = 0; i < 20; i++) {
      float l = audio_read(tmp, 320);
      if (l >= 0) noiseFloor += (l - noiseFloor) * 0.1f;
    }
    if (xTaskCreatePinnedToCore(micTask, "mic", 12288, nullptr, 2, nullptr, 1) != pdPASS) {
      xTaskCreatePinnedToCore(micTask, "mic", 8192, nullptr, 2, nullptr, 1);
    }
  }
  if (camReady) cam_start_presence(cfg.mirror != 0);

  int64_t nextFrame = nowMs();
  bool btnDown = false;
  int64_t btnT0 = 0;

  for (;;) {
    int64_t now = nowMs();

    bool dn = (gpio_get_level(BOOT_GPIO) == 0);
    if (dn && !btnDown) { btnDown = true; btnT0 = now; }
    if (dn && btnDown && now - btnT0 > 3000) portal_run("Setup (BOOT)");
    if (!dn && btnDown) {
      btnDown = false;
      if (now - btnT0 > 30 && now - btnT0 < 1500 && !askBusy && !utterReady) {
        bootListenUntil = now + 6000;
      }
    }

    if (webWakeReq && !askBusy && !utterReady) {
      webWakeReq = false;
      bootListenUntil = now + 6000;
    }
    if (webShowIpReq) {
      webShowIpReq = false;
      char ipbuf[24] = {0};
      net_ip(ipbuf, sizeof(ipbuf));
      shownText = std::string("http://") + ipbuf + " | " DESKBOT_HOSTNAME ".local";
      setSubtitle(shownText);
    }
    if (stateMux && xSemaphoreTake(stateMux, 0) == pdTRUE) {
      if (!webMoodReq.empty()) {
        mood = webMoodReq;
        webMoodReq.clear();
      }
      if (!webSubMood.empty()) {
        shownText = webSubReq;
        mood = webSubMood;
        if (shownText.empty()) subOn = false;
        else setSubtitle(shownText);
        webSubReq.clear();
        webSubMood.clear();
      }
      if (!webChatReq.empty() && !askBusy && !utterReady) {
        if (askWorkerReady && askSem) {
          askTextReq = webChatReq;
          webChatReq.clear();
          askIsVoice = false;
          askBusy = true;
          askDone = false;
          xSemaphoreGive(askSem);
        } else {
          webChatReq.clear();
          setSubtitle("Memorie insuficienta");
        }
      }
      xSemaphoreGive(stateMux);
    }

    if (askBusy && askDone) {
      askBusy = false;
      askDone = false;
      if (askFailed) { askFailed = false; eyes.confused(); }
      if (!shownText.empty()) setSubtitle(shownText);
      if (mood == "think" || mood.empty()) mood = "neutral";
    }

    if (utterReady && !askBusy) {
      int n = utterN;
      utterReady = false;
      if (askWorkerReady && askSem) {
        askVoiceSamples = n;
        askIsVoice = true;
        askBusy = true;
        askDone = false;
        xSemaphoreGive(askSem);
      } else {
        setSubtitle("Memorie insuficienta");
      }
    }

    if (now >= nextFrame) {
      nextFrame += 25;
      if (now > nextFrame + 100) nextFrame = now + 25;

      deskbot_presence_t pr = cam_presence();
      if (pr.arrived) {
        greetUntil = now + 4000;
        waveCooldown = now + 15000;
      } else if (pr.moving && pr.diff >= 20 && mood == "neutral" && now >= waveCooldown) {
        greetUntil = now + 2200;
        waveCooldown = now + 15000;
      }
      if (pr.moving) eyes.lookAt(pr.x, pr.y);

      std::string face = mood;
      if (askBusy) face = "think";
      else if (now < greetUntil) face = "happy";
      else if (pr.away && face == "neutral") face = "sleepy";
      if (stateMux && xSemaphoreTake(stateMux, 0) == pdTRUE) {
        activeFace = face;
        xSemaphoreGive(stateMux);
      }

      eyes.setListening(micListening || (now < bootListenUntil));
      eyes.setExpression(exprFromName(face.c_str()));
      eyes.tick((uint32_t)now);
      eyes.render();
      drawSubtitle(now);
      display_flush(gfx.fb, false);
    }

    vTaskDelay(pdMS_TO_TICKS(5));
  }
}
