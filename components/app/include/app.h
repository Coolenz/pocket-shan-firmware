#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t app_start(void);
/* Check that a configured microphone delivers fresh frames after app_start succeeds. */
esp_err_t app_check_startup_microphone(void);
/* Enable automatic sleep only after the normal boot and USB recovery checks pass. */
void app_enable_idle_sleep(void);
bool app_reserve_usb_capture(void);
void app_release_usb_capture(void);
bool app_reserve_firmware_update(void);
void app_release_firmware_update(void);
