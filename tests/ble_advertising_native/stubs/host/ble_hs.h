#pragma once

#include <stdint.h>

#include "host/ble_gap.h"

#define BLE_HS_FOREVER INT32_MAX
#define BLE_HS_CONN_HANDLE_NONE 0xffff
#define BLE_HS_EAGAIN 1
#define BLE_HS_EALREADY 2
#define BLE_HS_EINVAL 3
#define BLE_HS_ENOMEM 6
#define BLE_HS_EOS 11
#define BLE_HS_ETIMEOUT 13
#define BLE_HS_EBUSY 15
#define BLE_HS_ENOTSYNCED 22
#define BLE_HS_EPREEMPTED 29

int ble_hs_synced(void);
int ble_hs_id_copy_addr(uint8_t type, uint8_t *address, int *is_nrpa);
