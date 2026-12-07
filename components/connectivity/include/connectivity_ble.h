#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum { CONNECTIVITY_BLE_PACKET_MAX = 20, CONNECTIVITY_BLE_TRANSFER_MAX = 512 };
typedef enum {
    CONNECTIVITY_BLE_STATE, CONNECTIVITY_BLE_BREATH, CONNECTIVITY_BLE_DIAGNOSTICS,
    CONNECTIVITY_BLE_AUDIO_STATUS, CONNECTIVITY_BLE_PERIPHERALS, CONNECTIVITY_BLE_AUDIO_DELETE,
    CONNECTIVITY_BLE_BREATH_OBSERVATION, CONNECTIVITY_BLE_MIC_FAULTS, CONNECTIVITY_BLE_AIRFLOW_DIAGNOSTICS,
    CONNECTIVITY_BLE_GUIDE, CONNECTIVITY_BLE_EMOTION_PROFILE, CONNECTIVITY_BLE_STATE_EXTENDED,
    CONNECTIVITY_BLE_FEED_STATUS, CONNECTIVITY_BLE_AUDIO_STATUS_EXTENDED, CONNECTIVITY_BLE_LED_SETTINGS,
    CONNECTIVITY_BLE_CHANNEL_COUNT,
} connectivity_ble_channel_t;
typedef esp_err_t (*connectivity_ble_control_t)(const uint8_t *packet, size_t length, uint32_t session);
typedef esp_err_t (*connectivity_ble_transfer_t)(const uint8_t *packet, size_t length,
                                                uint8_t *data, size_t capacity, size_t *count);

/* Call once after NVS is initialized. Waits for connectable advertising. */
esp_err_t connectivity_ble_start(const char *device_name, connectivity_ble_control_t command,
                                 connectivity_ble_transfer_t transfer, connectivity_ble_transfer_t breath_replay,
                                 connectivity_ble_transfer_t breath_archive,
                                 connectivity_ble_control_t canteen_command);
/* A nonzero lifetime identifier for the peripheral's current control link. */
uint32_t connectivity_ble_control_session(void);
void connectivity_ble_publish(connectivity_ble_channel_t channel, const uint8_t *packet, size_t length);
