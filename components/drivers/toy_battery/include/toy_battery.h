#pragma once

#include <stdint.h>

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"

typedef struct {
    adc_oneshot_unit_handle_t adc;
    adc_cali_handle_t calibration;
    adc_channel_t channel;
    unsigned divider_num, divider_den;
    uint16_t empty_mv, full_mv;
} toy_battery_t;

/* Use a zero-initialized instance. The caller owns ADC1 and assigns unique GPIOs. */
esp_err_t toy_battery_init(toy_battery_t *battery, adc_oneshot_unit_handle_t adc1, int gpio,
                           unsigned divider_num, unsigned divider_den, uint16_t empty_mv, uint16_t full_mv);

/* Use from one task. Returns millivolts and a linear 0–100 estimate only on success. */
esp_err_t toy_battery_read(const toy_battery_t *battery, uint16_t *battery_mv, uint8_t *amount);

/* Releases calibration. The caller still owns the ADC unit and its channel configuration. */
esp_err_t toy_battery_deinit(toy_battery_t *battery);
