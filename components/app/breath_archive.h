#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum { BREATH_ARCHIVE_NONCE_LEN = 8 };

esp_err_t breath_archive_init(const uint8_t nonce[BREATH_ARCHIVE_NONCE_LEN]);
esp_err_t breath_archive_submit(uint32_t sequence, uint64_t completed_at_ms, uint8_t flags, int16_t peak_pa);
esp_err_t breath_archive_read(uint64_t now_ms, const uint8_t *request, size_t length,
                              uint8_t *data, size_t capacity, size_t *written);

/* Try to pause NVS writes without waiting. Call after initialization (or when disabled).
 * A successful reservation must be released by the same task. RAM submissions continue. */
bool breath_archive_reserve_usb_capture(void);
void breath_archive_release_usb_capture(void);

/* Wait up to timeout_ms for records already queued when flushing begins. */
esp_err_t breath_archive_flush(uint32_t timeout_ms);
