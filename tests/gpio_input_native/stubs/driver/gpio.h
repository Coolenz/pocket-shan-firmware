#pragma once

#include <stdint.h>

#include "esp_err.h"

enum { GPIO_MODE_INPUT = 1, GPIO_INTR_DISABLE = 0, GPIO_PULLUP_ENABLE = 1, GPIO_PULLUP_DISABLE = 0,
       GPIO_PULLDOWN_ENABLE = 1, GPIO_PULLDOWN_DISABLE = 0 };
typedef struct { uint64_t pin_bit_mask; int mode, pull_up_en, pull_down_en, intr_type; } gpio_config_t;
#define GPIO_IS_VALID_GPIO(pin) ((pin) >= 0 && (pin) < 49)

esp_err_t gpio_config(const gpio_config_t *config);
int gpio_get_level(int pin);
