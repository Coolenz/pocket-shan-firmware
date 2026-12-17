#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

enum {
    BSP_BATTERY_UNAVAILABLE = UINT8_MAX,
    BSP_BATTERY_MV_UNAVAILABLE = UINT16_MAX,
    BSP_PRESSURE_UNAVAILABLE = INT16_MIN,
};

typedef struct {
    bool nose_pressed, nose_down;
    int16_t pressure_pa;
    uint8_t squeeze;
    uint8_t battery;
    bool pressure_available;
    uint32_t pressure_sample_ms;  // Uptime at sample completion when pressure_available is true.
    bool airflow_active;
    bool airflow_unavailable;
    bool mic_airflow_enabled, mic_airflow_available;
    uint32_t mic_airflow_sequence, mic_airflow_epoch;
    uint32_t mic_airflow_sample_ms;  // Uptime at the end of the acoustic measurement window.
    uint16_t mic_airflow_low, mic_airflow_total;
} bsp_inputs_t;

typedef struct {
    uint8_t red, green, blue;
    uint8_t brightness;
    uint8_t halo;
    bool motor;
} bsp_outputs_t;

typedef enum {
    BSP_LIGHT_UNIFORM = 0,
    BSP_LIGHT_RING = 1,
    BSP_LIGHT_GRID = 2,
} bsp_led_layout_t;

typedef struct {
    bool mic_ready, button_ready, airflow_ready;
    bool airflow_raw, airflow_active, button_raw, button_down;
    uint32_t mic_samples, mic_nonzero;
    uint32_t mic_dma_overruns, mic_fifo_overruns, mic_read_errors;
    uint16_t mic_peak, button_presses, airflow_edges;
    uint8_t mic_capture_fault;
} bsp_diagnostics_t;

typedef struct {
    bool led_ready, motor_ready, fsr_ready, fsr_sample_valid, motor_active;
    bool sdp31_configured, battery_configured;
    uint16_t fsr_raw, battery_mv;
} bsp_peripherals_t;

esp_err_t bsp_init(void);
void bsp_set_standby(bool standby);
bool bsp_mic_in_standby(void);
// V12 only. Call with radio stopped and captures/updates excluded. Leaves outputs in standby.
// ESP_OK consumes the wake press; ESP_ERR_NOT_FINISHED keeps USB online until the next poll.
esp_err_t bsp_sleep_until_nose(void);
bsp_inputs_t bsp_read_inputs(uint32_t now_ms);
void bsp_write_outputs(const bsp_outputs_t *output);
uint8_t bsp_led_count(void);
bsp_led_layout_t bsp_led_default_layout(void);
uint8_t bsp_led_default_origin(void);
// Serialize with output writes. The next frame uses the new layout.
void bsp_led_set_layout(bsp_led_layout_t layout, uint8_t origin);
bsp_diagnostics_t bsp_read_diagnostics(void);
bsp_peripherals_t bsp_read_peripherals(void);
