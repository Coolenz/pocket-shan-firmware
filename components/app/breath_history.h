#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum { BREATH_BOOT_NONCE_LEN = 8, BREATH_WIRE_PRESET_COUNT = 3 };

uint8_t breath_observation_flags(bool valid, uint8_t preset);
void breath_history_init(const uint8_t nonce[BREATH_BOOT_NONCE_LEN]);
void breath_history_append(uint32_t sequence, uint64_t completed_at_ms, bool valid, int16_t peak_pa, uint8_t preset);
esp_err_t breath_history_read(uint64_t now_ms, const uint8_t *request, size_t length,
                              uint8_t *data, size_t capacity, size_t *written);
