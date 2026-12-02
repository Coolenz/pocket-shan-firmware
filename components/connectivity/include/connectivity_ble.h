#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum { CONNECTIVITY_BLE_PACKET_MAX = 20 };
typedef enum {
    CONNECTIVITY_BLE_STATE, CONNECTIVITY_BLE_BREATH, CONNECTIVITY_BLE_DIAGNOSTICS, CONNECTIVITY_BLE_CHANNEL_COUNT,
} connectivity_ble_channel_t;
typedef esp_err_t (*connectivity_ble_command_t)(const uint8_t *packet, size_t length);

/* Call once after NVS is initialized. Waits for connectable advertising. */
esp_err_t connectivity_ble_start(const char *device_name, connectivity_ble_command_t command);
void connectivity_ble_publish(connectivity_ble_channel_t channel, const uint8_t *packet, size_t length);
