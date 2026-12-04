#pragma once

#include "usb_ota.h"

usb_ota_boot_status_t usb_ota_prepare_boot(usb_ota_boot_status_t status);
void usb_ota_try_failed_service_rollback(void);
