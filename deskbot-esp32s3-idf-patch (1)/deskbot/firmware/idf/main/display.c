#include "display.h"
#include "config.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include <string.h>

static const char *TAG = "oled";
static bool ok = false;
static bool isSh1106 = false;
static uint8_t shadow[1024];
static bool shadowOk = false;

#ifdef CONFIG_SCCB_HARDWARE_I2C_DRIVER_NEW
#include "driver/i2c_master.h"
static i2c_master_bus_handle_t bus = NULL;
static i2c_master_dev_handle_t dev = NULL;

static bool bus_start(int sda, int scl, uint8_t *found_addr) {
  i2c_master_bus_config_t bcfg;
  memset(&bcfg, 0, sizeof(bcfg));
  bcfg.i2c_port = I2C_NUM_0;
  bcfg.sda_io_num = (gpio_num_t)sda;
  bcfg.scl_io_num = (gpio_num_t)scl;
  bcfg.clk_source = I2C_CLK_SRC_DEFAULT;
  bcfg.glitch_ignore_cnt = 7;
  bcfg.flags.enable_internal_pullup = true;
  if (i2c_new_master_bus(&bcfg, &bus) != ESP_OK) return false;
  uint8_t addr = 0;
  if (i2c_master_probe(bus, 0x3C, 50) == ESP_OK) addr = 0x3C;
  else if (i2c_master_probe(bus, 0x3D, 50) == ESP_OK) addr = 0x3D;
  if (!addr) return false;
  i2c_device_config_t dcfg;
  memset(&dcfg, 0, sizeof(dcfg));
  dcfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
  dcfg.device_address = addr;
  dcfg.scl_speed_hz = OLED_I2C_HZ;
  if (i2c_master_bus_add_device(bus, &dcfg, &dev) != ESP_OK) return false;
  *found_addr = addr;
  return true;
}

static void i2c_write_bytes(const uint8_t *pkt, size_t len) {
  if (dev) i2c_master_transmit(dev, pkt, len, 50);
}
#else
#include "driver/i2c.h"
static uint8_t oledAddr = 0;

static bool probe_addr(uint8_t addr) {
  i2c_cmd_handle_t c = i2c_cmd_link_create();
  i2c_master_start(c);
  i2c_master_write_byte(c, (uint8_t)((addr << 1) | I2C_MASTER_WRITE), true);
  i2c_master_stop(c);
  esp_err_t e = i2c_master_cmd_begin(I2C_NUM_0, c, pdMS_TO_TICKS(50));
  i2c_cmd_link_delete(c);
  return e == ESP_OK;
}

static bool bus_start(int sda, int scl, uint8_t *found_addr) {
  i2c_config_t conf;
  memset(&conf, 0, sizeof(conf));
  conf.mode = I2C_MODE_MASTER;
  conf.sda_io_num = sda;
  conf.scl_io_num = scl;
  conf.sda_pullup_en = GPIO_PULLUP_ENABLE;
  conf.scl_pullup_en = GPIO_PULLUP_ENABLE;
  conf.master.clk_speed = OLED_I2C_HZ;
  if (i2c_param_config(I2C_NUM_0, &conf) != ESP_OK) return false;
  if (i2c_driver_install(I2C_NUM_0, conf.mode, 0, 0, 0) != ESP_OK) return false;
  uint8_t addr = 0;
  if (probe_addr(0x3C)) addr = 0x3C;
  else if (probe_addr(0x3D)) addr = 0x3D;
  if (!addr) return false;
  oledAddr = addr;
  *found_addr = addr;
  return true;
}

static void i2c_write_bytes(const uint8_t *pkt, size_t len) {
  if (oledAddr) i2c_master_write_to_device(I2C_NUM_0, oledAddr, pkt, len, pdMS_TO_TICKS(50));
}
#endif

static void cmd(uint8_t c) {
  uint8_t pkt[2] = {0x00, c};
  i2c_write_bytes(pkt, sizeof(pkt));
}

bool display_init(int sda, int scl, bool sh1106) {
  isSh1106 = sh1106;
  uint8_t addr = 0;
  if (!bus_start(sda, scl, &addr)) {
    ESP_LOGW(TAG, "OLED nu raspunde la 0x3C/0x3D (SDA=%d SCL=%d)", sda, scl);
    return false;
  }
  const uint8_t initSeq[] = {
    0xAE, 0xD5, 0x80, 0xA8, 0x3F, 0xD3, 0x00, 0x40,
    0x8D, 0x14, 0x20, 0x02, 0xA1, 0xC8, 0xDA, 0x12,
    0x81, 0xCF, 0xD9, 0xF1, 0xDB, 0x40, 0xA4, 0xA6, 0xAF
  };
  for (size_t i = 0; i < sizeof(initSeq); i++) cmd(initSeq[i]);
  ok = true;
  shadowOk = false;
  ESP_LOGI(TAG, "OLED gasit la 0x%02X (%s)", addr, sh1106 ? "SH1106" : "SSD1306");
  return true;
}

bool display_ok(void) { return ok; }

void display_flush(const uint8_t *fb, bool force) {
  if (!ok) return;
  uint8_t pkt[129];
  pkt[0] = 0x40;
  for (int p = 0; p < 8; p++) {
    const uint8_t *row = fb + p * 128;
    if (!force && shadowOk && memcmp(row, shadow + p * 128, 128) == 0) continue;
    cmd((uint8_t)(0xB0 | p));
    cmd(isSh1106 ? 0x02 : 0x00);
    cmd(0x10);
    memcpy(pkt + 1, row, 128);
    i2c_write_bytes(pkt, sizeof(pkt));
    memcpy(shadow + p * 128, row, 128);
  }
  shadowOk = true;
}
