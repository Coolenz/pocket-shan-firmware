#pragma once

#include <stdint.h>

#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"

enum { TOY_FSR_RAW_MAX = 4095 };

typedef struct {
    adc_oneshot_unit_handle_t adc;
    adc_channel_t channel;
    uint16_t released_raw, pressed_raw;
    uint16_t previous_raw, older_raw;
} toy_fsr_t;

/* Initialize a zeroed instance using the caller's ADC1 unit, which must outlive it. */
esp_err_t toy_fsr_init(toy_fsr_t *fsr, adc_oneshot_unit_handle_t adc1, int gpio,
                       unsigned released_raw, unsigned pressed_raw);

/* Serial task context. Returns the latest unfiltered raw sample and a filtered 0–100 amount. */
esp_err_t toy_fsr_read(toy_fsr_t *fsr, uint8_t *amount, uint16_t *raw);
