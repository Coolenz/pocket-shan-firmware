#pragma once
#include <stdint.h>
#include "esp_err.h"

enum { GPIO_MODE_OUTPUT = 2, GPIO_PIN_COUNT = 49, GPIO_PULLUP_DISABLE = 0,
       GPIO_PULLDOWN_ENABLE = 1, GPIO_INTR_DISABLE = 0 };
#define GPIO_IS_VALID_OUTPUT_GPIO(pin) ((pin) >= 0 && (pin) < GPIO_PIN_COUNT)
typedef struct { uint64_t pin_bit_mask; int mode, pull_down_en, pull_up_en, intr_type; } gpio_config_t;
esp_err_t gpio_set_level(int pin, unsigned level);
esp_err_t gpio_config(const gpio_config_t *config);
