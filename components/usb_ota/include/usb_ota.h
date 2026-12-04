#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    uint32_t sample_rate;
    uint8_t sample_bytes;
    esp_err_t (*begin)(size_t count);
    size_t (*read)(uint8_t *pcm, size_t capacity, uint32_t timeout_ms);
    esp_err_t (*end)(void);
    /* Optional paired callbacks to exclude asynchronous microphone users. */
    bool (*reserve)(void);
    void (*release)(void);
} usb_ota_pcm_source_t;

typedef struct {
    bool (*reserve)(void);
    void (*release)(void);
} usb_ota_update_guard_t;

typedef enum {
    USB_OTA_BOOT_READY,
    USB_OTA_BOOT_BSP_FAILED,
    USB_OTA_BOOT_APP_FAILED,
    USB_OTA_BOOT_VERIFY_FAILED,
} usb_ota_boot_status_t;

/* Optional. Register a persistent source before starting the USB service. */
void usb_ota_set_pcm_source(const usb_ota_pcm_source_t *source);

/* Optional. Register persistent callbacks before starting the USB service. */
void usb_ota_set_update_guard(const usb_ota_update_guard_t *guard);

/* Call once with the board and application startup result. */
esp_err_t usb_ota_start(usb_ota_boot_status_t status);
