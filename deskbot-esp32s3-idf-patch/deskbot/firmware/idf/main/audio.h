#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

bool audio_init(int sck, int ws, int sd);
float audio_read(int16_t *out, int n);

bool wake_init(void);
int wake_chunk(void);
bool wake_detect(int16_t *chunk);

int audio_record(int16_t *pcm, int maxSamples, int waitMs, float *noise);

#ifdef __cplusplus
}
#endif
