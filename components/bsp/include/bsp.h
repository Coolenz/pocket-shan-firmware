#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

enum { BSP_BATTERY_UNAVAILABLE = UINT8_MAX, BSP_PRESSURE_UNAVAILABLE = INT16_MIN };

typedef struct {
    bool nose_pressed;
    int16_t pressure_pa;
    uint8_t squeeze;
    uint8_t battery;
    bool pressure_available;
    bool airflow_active;
} bsp_inputs_t;

typedef struct {
    uint8_t red, green, blue;
    uint8_t brightness;
    uint8_t halo;
    bool motor;
} bsp_outputs_t;

typedef struct {
    bool mic_ready, button_ready, airflow_ready;
    bool airflow_raw, airflow_active, button_raw, button_down;
    uint32_t mic_samples, mic_nonzero;
    uint16_t mic_peak, button_presses, airflow_edges;
} bsp_diagnostics_t;

esp_err_t bsp_init(void);
bsp_inputs_t bsp_read_inputs(uint32_t now_ms);
void bsp_write_outputs(const bsp_outputs_t *output);
bsp_diagnostics_t bsp_read_diagnostics(void);
