#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t app_start(void);
bool app_reserve_usb_capture(void);
void app_release_usb_capture(void);
bool app_reserve_firmware_update(void);
void app_release_firmware_update(void);
