#pragma once

#include "bsp.h"

typedef struct {
    uint8_t layout, scale, halo, origin;
} led_settings_t;

led_settings_t led_settings_default(void);
bool led_settings_valid(const led_settings_t *settings);
// Falls back to defaults and returns the storage or validation error if no settings can be loaded.
esp_err_t led_settings_load(led_settings_t *settings);
// The caller reserves flash access for the duration of this operation.
esp_err_t led_settings_save(const led_settings_t *settings);
void led_settings_apply(const led_settings_t *settings);
void led_settings_render(const led_settings_t *settings, bsp_outputs_t *output);
