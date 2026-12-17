#pragma once

#include <stdint.h>
#include <stdbool.h>

#include "host/ble_gap.h"
#include "host/ble_uuid.h"

int ble_advertising_init(const ble_uuid128_t *canteen_uuid, const ble_uuid128_t *toy_uuid,
                         ble_gap_event_fn *on_gap_event);
typedef void ble_advertising_start_fn(int result);
void ble_advertising_sync(uint8_t address_type, ble_advertising_start_fn *on_start);
void ble_advertising_reset(void);
void ble_advertising_pause(bool pause);
void ble_advertising_deinit(void);
void ble_advertising_on_event(const struct ble_gap_event *event);
