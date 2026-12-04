#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    TOY_GPIO_IDLE_AUTO,
    TOY_GPIO_ACTIVE_HIGH,
    TOY_GPIO_ACTIVE_LOW,
} toy_gpio_input_polarity_t;

typedef struct {
    int pin;
    uint32_t candidate_at, last_sample_at;
    uint16_t debounce_ms;
    toy_gpio_input_polarity_t polarity;
    bool sampled, ready;
    bool idle, raw, stable;
} toy_gpio_input_t;

esp_err_t toy_gpio_input_init(toy_gpio_input_t *input, int pin, bool pull_up, uint16_t debounce_ms,
                             toy_gpio_input_polarity_t polarity);
// Start polling once the physical input has settled. Initial idle confirmation does not emit an edge.
// Sampling gaps greater than 50 ms restart any pending debounce.
bool toy_gpio_input_sample(toy_gpio_input_t *input, uint32_t now_ms);
bool toy_gpio_input_active(const toy_gpio_input_t *input);
