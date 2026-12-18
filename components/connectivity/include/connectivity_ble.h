#pragma once

#include <stdbool.h>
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
    CONNECTIVITY_BLE_PREFERENCES, CONNECTIVITY_BLE_PALETTE, CONNECTIVITY_BLE_GUIDE_TIMING,
    CONNECTIVITY_BLE_LAMP, CONNECTIVITY_BLE_CHANNEL_COUNT,
} connectivity_ble_channel_t;
typedef esp_err_t (*connectivity_ble_control_t)(const uint8_t *packet, size_t length, uint32_t session);
typedef esp_err_t (*connectivity_ble_transfer_t)(const uint8_t *packet, size_t length,
                                                uint8_t *data, size_t capacity, size_t *count);

typedef struct {
    uint8_t address[6];  // BLE identity in display order.
    bool synced, advertising, connected;
    uint16_t interval_ms;
    uint32_t starts;
    int last_error;
} connectivity_ble_status_t;

/* Read the latest GAP state from another task without sending a radio command. */
bool connectivity_ble_get_status(connectivity_ble_status_t *out);
/* Called from the application task after startup. Never interrupt an active link. */
void connectivity_ble_request_discovery(void);
/* Lifecycle calls are serialized by the application task. An active operation or
 * a new control/transfer within idle_ms returns ESP_ERR_INVALID_STATE. */
esp_err_t connectivity_ble_suspend(uint32_t idle_ms);
esp_err_t connectivity_ble_resume(void);

/* Call once after NVS is initialized. Waits for connectable advertising. */
esp_err_t connectivity_ble_start(const char *device_name, connectivity_ble_control_t command,
                                 connectivity_ble_transfer_t transfer, connectivity_ble_transfer_t breath_replay,
                                 connectivity_ble_transfer_t breath_archive,
                                 connectivity_ble_control_t canteen_command);
/* A nonzero lifetime identifier for the peripheral's current control link. */
uint32_t connectivity_ble_control_session(void);
/* Best effort, nonblocking. Missing ranges can be read from the committed clip. */
void connectivity_ble_offer_audio(uint32_t id, uint32_t offset, const uint8_t *data, size_t length);
void connectivity_ble_publish(connectivity_ble_channel_t channel, const uint8_t *packet, size_t length);
