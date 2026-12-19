#include "audio.h"
#include "config.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <string.h>

#if DESKBOT_WAKEWORD
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "model_path.h"
#endif

static const char *TAG = "audio";
static i2s_chan_handle_t rx = NULL;
static int32_t rawBuf[512];
static float dcMic = 0.0f;

#if DESKBOT_WAKEWORD
static srmodel_list_t *srModels = NULL;
static const esp_wn_iface_t *wn = NULL;
static model_iface_data_t *wnData = NULL;
static int wnChunk = 0;
#endif

bool audio_init(int sck, int ws, int sd) {
  i2s_chan_config_t ccfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  ccfg.dma_desc_num = 8;
  ccfg.dma_frame_num = 512;
  if (i2s_new_channel(&ccfg, NULL, &rx) != ESP_OK) return false;

  i2s_std_config_t scfg;
  memset(&scfg, 0, sizeof(scfg));
  i2s_std_clk_config_t clk_def = I2S_STD_CLK_DEFAULT_CONFIG(RATE);
  i2s_std_slot_config_t slot_def = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO);
  slot_def.slot_mask = I2S_STD_SLOT_LEFT;
  scfg.clk_cfg = clk_def;
  scfg.slot_cfg = slot_def;
  scfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
  scfg.gpio_cfg.bclk = (gpio_num_t)sck;
  scfg.gpio_cfg.ws = (gpio_num_t)ws;
  scfg.gpio_cfg.dout = I2S_GPIO_UNUSED;
  scfg.gpio_cfg.din = (gpio_num_t)sd;
  if (i2s_channel_init_std_mode(rx, &scfg) != ESP_OK) return false;
  if (i2s_channel_enable(rx) != ESP_OK) return false;
  ESP_LOGI(TAG, "I2S mic OK (SCK=%d WS=%d SD=%d)", sck, ws, sd);
  return true;
}

float audio_read(int16_t *out, int n) {
  if (!rx || n <= 0) { vTaskDelay(pdMS_TO_TICKS(10)); return -1.0f; }
  int done = 0;
  long sum = 0;
  while (done < n) {
    int want = n - done;
    if (want > 512) want = 512;
    size_t got = 0;
    esp_err_t e = i2s_channel_read(rx, rawBuf, (size_t)want * 4, &got, pdMS_TO_TICKS(100));
    if (e != ESP_OK || got == 0) { vTaskDelay(pdMS_TO_TICKS(5)); return -1.0f; }
    int cnt = (int)(got / 4);
    for (int i = 0; i < cnt; i++) {
      int32_t v = rawBuf[i] >> 14;
      dcMic += ((float)v - dcMic) * 0.002f;
      v -= (int32_t)dcMic;
      if (v > 32000) v = 32000;
      if (v < -32000) v = -32000;
      out[done + i] = (int16_t)v;
      sum += abs((int)v);
    }
    done += cnt;
  }
  return (float)sum / n;
}

bool wake_init(void) {
#if !DESKBOT_WAKEWORD
  return false;
#else
  srModels = esp_srmodel_init("model");
  if (!srModels) {
    ESP_LOGW(TAG, "Partitia 'model' lipseste -> wake word dezactivat");
    return false;
  }
  char *name = esp_srmodel_filter(srModels, ESP_WN_PREFIX, "hiesp");
  if (!name) name = esp_srmodel_filter(srModels, ESP_WN_PREFIX, NULL);
  if (!name) {
    ESP_LOGW(TAG, "Niciun model WakeNet in partitie");
    return false;
  }
  wn = esp_wn_handle_from_name(name);
  if (!wn) return false;
  wnData = wn->create(name, DET_MODE_95);
  if (!wnData) {
    ESP_LOGW(TAG, "WakeNet create(%s) a esuat", name);
    return false;
  }
  wnChunk = wn->get_samp_chunksize(wnData);
  ESP_LOGI(TAG, "WakeNet gata: %s (chunk=%d samples)", name, wnChunk);
  return true;
#endif
}

int wake_chunk(void) {
#if DESKBOT_WAKEWORD
  return wnChunk > 0 ? wnChunk : 512;
#else
  return 512;
#endif
}

bool wake_detect(int16_t *chunk) {
#if DESKBOT_WAKEWORD
  if (!wn || !wnData) return false;
  wakenet_state_t st = wn->detect(wnData, chunk);
  if (st == WAKENET_DETECTED) {
    if (wn->clean) wn->clean(wnData);
    return true;
  }
#else
  (void)chunk;
#endif
  return false;
}

int audio_record(int16_t *pcm, int maxSamples, int waitMs, float *noise) {
  const int BLK = 320;
  if (!pcm || !noise || maxSamples < BLK * 2) return 0;
  static int16_t prev[320], cur[320];
  memset(prev, 0, sizeof(prev));
  int64_t t0 = esp_timer_get_time() / 1000;
  bool triggered = (waitMs <= 0);
  int n = 0;

  if (!triggered) {
    while ((esp_timer_get_time() / 1000) - t0 < waitMs) {
      float lvl = audio_read(cur, BLK);
      if (lvl < 0) return 0;
      if (lvl > (*noise) * 2.8f + 220.0f) {
        triggered = true;
        memcpy(pcm, prev, sizeof(prev));
        memcpy(pcm + BLK, cur, sizeof(cur));
        n = 2 * BLK;
        break;
      }
      *noise += (lvl - *noise) * 0.02f;
      memcpy(prev, cur, sizeof(cur));
    }
  }
  if (!triggered) return 0;

  int64_t silentSince = esp_timer_get_time() / 1000;
  while (n + BLK <= maxSamples) {
    float lvl = audio_read(pcm + n, BLK);
    if (lvl < 0) break;
    n += BLK;
    int64_t now = esp_timer_get_time() / 1000;
    if (lvl > (*noise) * 2.3f + 200.0f) silentSince = now;
    if (now - silentSince > 700 && n > RATE / 2) break;
  }
  return n;
}
