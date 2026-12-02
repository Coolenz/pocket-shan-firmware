#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum { BSP_MIC_SAMPLE_RATE = 48000, BSP_MIC_SAMPLE_BYTES = 3 };

esp_err_t bsp_mic_record_begin(size_t count);
size_t bsp_mic_record_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms);
esp_err_t bsp_mic_record_end(void);
