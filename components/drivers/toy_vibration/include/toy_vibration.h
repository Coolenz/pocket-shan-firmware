#pragma once

#include <stdbool.h>

#include "esp_err.h"

typedef struct {
    int gpio;
    bool active_high;
    bool initialized;
} toy_vibration_t;

/* Initialize a zeroed instance for one BSP-owned GPIO connected to an external motor switch. */
esp_err_t toy_vibration_init(toy_vibration_t *motor, int gpio, bool active_high);
esp_err_t toy_vibration_set(const toy_vibration_t *motor, bool active);
