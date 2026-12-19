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
static SemaphoreHandle_t camMtx = NULL;
static portMUX_TYPE presSpin = portMUX_INITIALIZER_UNLOCKED;
static deskbot_presence_t pres = {0};
static int64_t lastMoveUs = 0;
static bool wasAway = false;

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
  c.frame_size = FRAMESIZE_UXGA;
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
  if (sn) sn->set_framesize(sn, FRAMESIZE_QQVGA);
  camMtx = xSemaphoreCreateMutex();
  ok = true;
  ESP_LOGI(TAG, "Camera OK");
  return true;
}

bool cam_ok(void) { return ok; }

bool cam_photo(uint8_t **jpg, size_t *len) {
  if (!ok || !camMtx) return false;
  xSemaphoreTake(camMtx, portMAX_DELAY);
  sensor_t *sn = esp_camera_sensor_get();
  if (sn) { sn->set_framesize(sn, FRAMESIZE_UXGA); sn->set_quality(sn, 10); }
  vTaskDelay(pdMS_TO_TICKS(400));
  for (int i = 0; i < 3; i++) {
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
  if (sn) { sn->set_framesize(sn, FRAMESIZE_QQVGA); sn->set_quality(sn, 12); }
  xSemaphoreGive(camMtx);
  return got;
}

static void presTask(void *arg) {
  (void)arg;
  static uint8_t prevGrid[16 * 12];
  bool hasPrev = false;
  uint8_t *rgb = (uint8_t *)heap_caps_malloc(160 * 120 * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!rgb) rgb = (uint8_t *)malloc(160 * 120 * 3);
  lastMoveUs = esp_timer_get_time();

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(220));
    if (!ok || !rgb) continue;
    if (xSemaphoreTake(camMtx, pdMS_TO_TICKS(50)) != pdTRUE) continue;
    camera_fb_t *fb = esp_camera_fb_get();
    bool dec = (fb != NULL) && fmt2rgb888(fb->buf, fb->len, PIXFORMAT_JPEG, rgb);
    if (fb) esp_camera_fb_return(fb);
    xSemaphoreGive(camMtx);
    if (!dec) continue;

    uint8_t grid[16 * 12];
    int diffCnt = 0;
    float sumX = 0.0f, sumY = 0.0f;
    for (int gy = 0; gy < 12; gy++) {
      for (int gx = 0; gx < 16; gx++) {
        int px = (gy * 10 + 5) * 160 + (gx * 10 + 5);
        uint8_t luma = (uint8_t)((rgb[px * 3] + rgb[px * 3 + 1] * 2 + rgb[px * 3 + 2]) >> 2);
        int idx = gy * 16 + gx;
        grid[idx] = luma;
        if (hasPrev && abs((int)luma - (int)prevGrid[idx]) > 22) {
          diffCnt++;
          sumX += ((float)gx / 15.0f) * 2.0f - 1.0f;
          sumY += ((float)gy / 11.0f) * 2.0f - 1.0f;
        }
      }
    }
    memcpy(prevGrid, grid, sizeof(grid));
    hasPrev = true;

    int64_t now = esp_timer_get_time();
    taskENTER_CRITICAL(&presSpin);
    if (diffCnt >= 4) {
      float nx = sumX / (float)diffCnt;
      if (camMirror) nx = -nx;
      float ny = sumY / (float)diffCnt;
      pres.x += (nx - pres.x) * 0.25f;
      pres.y += (ny - pres.y) * 0.25f;
      pres.moving = true;
      if (wasAway) { pres.arrived = true; wasAway = false; }
      pres.away = false;
      lastMoveUs = now;
    } else {
      pres.moving = false;
      if (now - lastMoveUs > 120LL * 1000000LL) { pres.away = true; wasAway = true; }
    }
    taskEXIT_CRITICAL(&presSpin);
  }
}

void cam_start_presence(bool mirror) {
  camMirror = mirror;
  if (ok) xTaskCreatePinnedToCore(presTask, "cam", 6144, NULL, 1, NULL, 0);
}

deskbot_presence_t cam_presence(void) {
  taskENTER_CRITICAL(&presSpin);
  deskbot_presence_t p = pres;
  pres.arrived = false;
  taskEXIT_CRITICAL(&presSpin);
  return p;
}
