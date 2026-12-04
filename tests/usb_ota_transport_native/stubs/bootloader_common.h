#pragma once

#include "esp_app_format.h"
#include "esp_err.h"

typedef enum { ESP_IMAGE_BOOTLOADER, ESP_IMAGE_APPLICATION } esp_image_type;

esp_err_t bootloader_common_check_chip_validity(const esp_image_header_t *header, esp_image_type type);
