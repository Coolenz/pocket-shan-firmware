#pragma once

#include "connectivity_ble.h"
#include "host/ble_gatt.h"

const ble_uuid128_t *canteen_ble_uuid(void);
int canteen_ble_register(connectivity_ble_control_t command);

// The NimBLE host task owns the GATT connection handles.
uint32_t connectivity_ble_session_for_connection(uint16_t connection);
