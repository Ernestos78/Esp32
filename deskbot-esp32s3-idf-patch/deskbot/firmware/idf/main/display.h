#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

bool display_init(int sda, int scl, bool sh1106);
bool display_ok(void);
void display_flush(const uint8_t *fb, bool force);

#ifdef __cplusplus
}
#endif
