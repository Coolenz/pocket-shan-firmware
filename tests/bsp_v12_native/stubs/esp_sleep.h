#pragma once
#include "esp_err.h"

enum { ESP_SLEEP_WAKEUP_GPIO = 7, ESP_ERR_SLEEP_REJECT = ESP_ERR_INVALID_STATE,
       ESP_ERR_NOT_FINISHED = 0x10c };

esp_err_t esp_sleep_enable_gpio_wakeup(void);
esp_err_t esp_sleep_disable_wakeup_source(int source);
esp_err_t esp_light_sleep_start(void);
