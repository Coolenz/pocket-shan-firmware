#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    uint32_t sample_rate;
    uint8_t sample_bytes;
    esp_err_t (*begin)(size_t count);
    size_t (*read)(uint8_t *pcm, size_t capacity, uint32_t timeout_ms);
    esp_err_t (*end)(void);
} usb_ota_pcm_source_t;

/* Optional. Register a persistent source before starting the USB service. */
void usb_ota_set_pcm_source(const usb_ota_pcm_source_t *source);

/* Call once after application startup checks pass. */
esp_err_t usb_ota_start(void);
