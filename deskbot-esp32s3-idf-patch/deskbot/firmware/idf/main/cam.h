#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

bool deskbot_cam_init(const char *pins);
bool cam_ok(void);
bool cam_photo(uint8_t **jpg, size_t *len);

typedef struct {
  bool moving;
  float x, y;
  bool away;
  bool arrived;
  bool ok;
  int diff;
  uint32_t frames;
} deskbot_presence_t;

void cam_start_presence(bool mirror);
void cam_set_flip(bool vflip, bool hmirror);
void cam_get_flip(bool *vflip, bool *hmirror);
deskbot_presence_t cam_presence(void);

#ifdef __cplusplus
}
#endif
