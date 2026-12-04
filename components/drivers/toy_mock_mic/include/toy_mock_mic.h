#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t toy_mock_mic_init(uint32_t sample_rate, uint8_t sample_bytes);
void toy_mock_mic_set_standby(bool standby);
bool toy_mock_mic_in_standby(void);

// The task that begins a capture owns it until end, including after the last frame is read.
esp_err_t toy_mock_mic_begin(size_t count);

// Capacity and result count whole signed 24-bit little-endian samples.
// A zero timeout reads only samples already due at the call.
size_t toy_mock_mic_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms);

// Releases the capture even when unread samples cause ESP_ERR_INVALID_SIZE.
esp_err_t toy_mock_mic_end(void);
