#include "cam.h"
#include "esp_camera.h"
#include "img_converters.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "cam";
static bool ok = false;
static bool camMirror = false;
static bool camVFlip = false;
static bool camHMirror = false;
static SemaphoreHandle_t camMtx = NULL;
static portMUX_TYPE presSpin = portMUX_INITIALIZER_UNLOCKED;
static deskbot_presence_t pres = {0};
static int64_t lastMoveUs = 0;
static bool wasAway = false;

static void apply_sensor_flip(sensor_t *sn) {
  if (!sn) return;
  if (sn->set_vflip) sn->set_vflip(sn, camVFlip ? 1 : 0);
  if (sn->set_hmirror) sn->set_hmirror(sn, camHMirror ? 1 : 0);
}

static void apply_sensor_tuning(sensor_t *sn) {
  if (!sn) return;
  if (sn->set_whitebal) sn->set_whitebal(sn, 1);
  if (sn->set_awb_gain) sn->set_awb_gain(sn, 1);
  if (sn->set_wb_mode) sn->set_wb_mode(sn, 0);
  if (sn->set_exposure_ctrl) sn->set_exposure_ctrl(sn, 1);
  if (sn->set_aec2) sn->set_aec2(sn, 1);
  if (sn->set_ae_level) sn->set_ae_level(sn, 0);
  if (sn->set_gain_ctrl) sn->set_gain_ctrl(sn, 1);
  if (sn->set_gainceiling) sn->set_gainceiling(sn, GAINCEILING_8X);
  if (sn->set_bpc) sn->set_bpc(sn, 1);
  if (sn->set_wpc) sn->set_wpc(sn, 1);
  if (sn->set_raw_gma) sn->set_raw_gma(sn, 1);
  if (sn->set_lenc) sn->set_lenc(sn, 1);
  if (sn->set_dcw) sn->set_dcw(sn, 1);
  if (sn->set_special_effect) sn->set_special_effect(sn, 0);
  if (sn->set_brightness) sn->set_brightness(sn, 0);
  if (sn->set_contrast) sn->set_contrast(sn, 0);
  if (sn->set_saturation) sn->set_saturation(sn, 0);
  apply_sensor_flip(sn);
}

bool deskbot_cam_init(const char *pins) {
  if (!pins) return false;
  char buf[96];
  size_t plen = strlen(pins);
  if (plen >= sizeof(buf)) plen = sizeof(buf) - 1;
  memcpy(buf, pins, plen);
  buf[plen] = '\0';

  int p[14];
  int n = 0;
  char *cur = buf;
  while (cur && *cur && n < 14) {
    char *comma = strchr(cur, ',');
    if (comma) *comma = '\0';
    p[n++] = atoi(cur);
    cur = comma ? (comma + 1) : NULL;
  }
  if (n < 14) { ESP_LOGW(TAG, "camera pins need 14 numbers"); return false; }

  camera_config_t c;
  memset(&c, 0, sizeof(c));
  c.pin_pwdn = -1;
  c.pin_reset = -1;
  c.pin_xclk = p[0];
  c.pin_sccb_sda = p[1];
  c.pin_sccb_scl = p[2];
  c.pin_d0 = p[3];
  c.pin_d1 = p[4];
  c.pin_d2 = p[5];
  c.pin_d3 = p[6];
  c.pin_d4 = p[7];
  c.pin_d5 = p[8];
  c.pin_d6 = p[9];
  c.pin_d7 = p[10];
  c.pin_vsync = p[11];
  c.pin_href = p[12];
  c.pin_pclk = p[13];
  c.xclk_freq_hz = 20000000;
  c.ledc_timer = LEDC_TIMER_0;
  c.ledc_channel = LEDC_CHANNEL_0;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size = FRAMESIZE_SVGA;
  c.jpeg_quality = 12;
  c.fb_count = 2;
  c.fb_location = CAMERA_FB_IN_PSRAM;
  c.grab_mode = CAMERA_GRAB_LATEST;
  c.sccb_i2c_port = 1;

  if (esp_camera_init(&c) != ESP_OK) {
    ESP_LOGW(TAG, "Camera init esuat");
    return false;
  }
  sensor_t *sn = esp_camera_sensor_get();
  if (sn) {
    apply_sensor_tuning(sn);
    if (sn->set_framesize) sn->set_framesize(sn, FRAMESIZE_QQVGA);
  }
  camMtx = xSemaphoreCreateMutex();
  ok = true;
  ESP_LOGI(TAG, "Camera OK (OV5640 ISP tuning activ)");
  return true;
}

bool cam_ok(void) { return ok; }

bool cam_photo(uint8_t **jpg, size_t *len) {
  if (!ok || !camMtx) return false;
  xSemaphoreTake(camMtx, portMAX_DELAY);
  sensor_t *sn = esp_camera_sensor_get();
  if (sn) {
    if (sn->set_framesize) sn->set_framesize(sn, FRAMESIZE_SVGA);
    if (sn->set_quality) sn->set_quality(sn, 12);
    apply_sensor_flip(sn);
  }
  vTaskDelay(pdMS_TO_TICKS(650));
  for (int i = 0; i < 4; i++) {
    camera_fb_t *d = esp_camera_fb_get();
    if (d) esp_camera_fb_return(d);
  }
  camera_fb_t *fb = esp_camera_fb_get();
  bool got = false;
  if (fb && fb->len > 0) {
    *jpg = (uint8_t *)heap_caps_malloc(fb->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!*jpg) *jpg = (uint8_t *)malloc(fb->len);
    if (*jpg) {
      memcpy(*jpg, fb->buf, fb->len);
      *len = fb->len;
      got = true;
    }
    esp_camera_fb_return(fb);
  }
  if (sn) {
    if (sn->set_framesize) sn->set_framesize(sn, FRAMESIZE_QQVGA);
    if (sn->set_quality) sn->set_quality(sn, 12);
    apply_sensor_flip(sn);
    for (int i = 0; i < 2; i++) {
      camera_fb_t *d = esp_camera_fb_get();
      if (d) esp_camera_fb_return(d);
    }
  }
  xSemaphoreGive(camMtx);
  return got;
}

static void presTask(void *arg) {
  (void)arg;
  static uint8_t prevGrid[16 * 12];
  bool hasPrev = false;
  uint8_t *rgb = (uint8_t *)heap_caps_malloc(160 * 120 * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!rgb) rgb = (uint8_t *)malloc(160 * 120 * 3);
  if (!rgb) {
    ESP_LOGE(TAG, "Nu pot aloca buffer RGB pentru detectie prezenta");
    vTaskDelete(NULL);
    return;
  }
  lastMoveUs = esp_timer_get_time();
  uint32_t frameCnt = 0;
  uint32_t decFail = 0;

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(220));
    if (!ok) continue;
    if (xSemaphoreTake(camMtx, pdMS_TO_TICKS(50)) != pdTRUE) continue;
    camera_fb_t *fb = esp_camera_fb_get();
    bool validSize = (fb != NULL && fb->format == PIXFORMAT_JPEG && fb->width == 160 && fb->height == 120 && fb->len > 0);
    bool dec = validSize && fmt2rgb888(fb->buf, fb->len, PIXFORMAT_JPEG, rgb);
    if (fb) esp_camera_fb_return(fb);
    xSemaphoreGive(camMtx);
    if (!dec) {
      if (validSize && ++decFail % 20 == 1) {
        ESP_LOGW(TAG, "fmt2rgb888 esuat (%u)", (unsigned)decFail);
      }
      continue;
    }
    frameCnt++;

    uint8_t grid[16 * 12];
    int diffCnt = 0;
    float sumX = 0.0f, sumY = 0.0f;
    for (int gy = 0; gy < 12; gy++) {
      for (int gx = 0; gx < 16; gx++) {
        int px = (gy * 10 + 5) * 160 + (gx * 10 + 5);
        uint8_t luma = (uint8_t)((rgb[px * 3] + rgb[px * 3 + 1] * 2 + rgb[px * 3 + 2]) >> 2);
        int idx = gy * 16 + gx;
        grid[idx] = luma;
        if (hasPrev && abs((int)luma - (int)prevGrid[idx]) > 15) {
          diffCnt++;
          sumX += ((float)gx / 15.0f) * 2.0f - 1.0f;
          sumY += ((float)gy / 11.0f) * 2.0f - 1.0f;
        }
      }
    }
    memcpy(prevGrid, grid, sizeof(grid));
    hasPrev = true;

    // Ignora schimbarile globale bruste de lumina (ex: lampa / AEC)
    bool realMove = (diffCnt >= 3 && diffCnt <= 140);
    int64_t now = esp_timer_get_time();
    bool logArr = false, logAway = false;
    taskENTER_CRITICAL(&presSpin);
    pres.ok = true;
    pres.diff = diffCnt;
    pres.frames = frameCnt;
    if (realMove) {
      float nx = sumX / (float)diffCnt;
      if (camMirror && !camHMirror) nx = -nx;
      float ny = sumY / (float)diffCnt;
      pres.x += (nx - pres.x) * 0.30f;
      pres.y += (ny - pres.y) * 0.30f;
      pres.moving = true;
      if (wasAway) { pres.arrived = true; wasAway = false; logArr = true; }
      pres.away = false;
      lastMoveUs = now;
    } else {
      pres.moving = false;
      if (!wasAway && (now - lastMoveUs > 35LL * 1000000LL)) {
        pres.away = true;
        wasAway = true;
        logAway = true;
      }
    }
    taskEXIT_CRITICAL(&presSpin);
    if (logArr) ESP_LOGI(TAG, "Prezenta detectata! (diff=%d)", diffCnt);
    if (logAway) ESP_LOGI(TAG, "Nicio miscare 35s -> sleepy");
  }
}

void cam_set_flip(bool vflip, bool hmirror) {
  camVFlip = vflip;
  camHMirror = hmirror;
  camMirror = hmirror;
  if (ok && camMtx && xSemaphoreTake(camMtx, pdMS_TO_TICKS(500)) == pdTRUE) {
    sensor_t *sn = esp_camera_sensor_get();
    apply_sensor_flip(sn);
    xSemaphoreGive(camMtx);
  }
}

void cam_get_flip(bool *vflip, bool *hmirror) {
  if (vflip) *vflip = camVFlip;
  if (hmirror) *hmirror = camHMirror;
}

void cam_start_presence(bool mirror) {
  camMirror = mirror;
  if (ok) {
    if (xTaskCreatePinnedToCore(presTask, "cam", 8192, NULL, 1, NULL, 0) != pdPASS) {
      xTaskCreatePinnedToCore(presTask, "cam", 6144, NULL, 1, NULL, 0);
    }
  }
}

deskbot_presence_t cam_presence(void) {
  taskENTER_CRITICAL(&presSpin);
  deskbot_presence_t p = pres;
  pres.arrived = false;
  taskEXIT_CRITICAL(&presSpin);
  return p;
}
