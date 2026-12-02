#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    int pin;
    uint32_t candidate_at;
    uint16_t debounce_ms;
    bool idle, raw, stable;
} toy_gpio_input_t;

esp_err_t toy_gpio_input_init(toy_gpio_input_t *input, int pin, bool pull_up, uint16_t debounce_ms);
void toy_gpio_input_capture_idle(toy_gpio_input_t *input, uint32_t now_ms);
bool toy_gpio_input_sample(toy_gpio_input_t *input, uint32_t now_ms);
