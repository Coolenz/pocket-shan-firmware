#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum { TOY_I2S_MIC_PCM_BYTES = 3 };

typedef struct {
    uint32_t samples;
    uint32_t nonzero;
    uint16_t peak;
} toy_i2s_mic_stats_t;

esp_err_t toy_i2s_mic_init(int sd, int ws, int sck, uint32_t sample_rate);
void toy_i2s_mic_poll(void);
toy_i2s_mic_stats_t toy_i2s_mic_stats(void);
esp_err_t toy_i2s_mic_record_begin(size_t count);
size_t toy_i2s_mic_record_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms);
esp_err_t toy_i2s_mic_record_end(void);
