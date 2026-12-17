#pragma once
#include "esp_err.h"

#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_RETURN_ON_ERROR(expr, ...) do { \
    esp_err_t err = (expr); \
    if (err != ESP_OK) return err; \
} while (0)
