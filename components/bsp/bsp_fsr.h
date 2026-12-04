#pragma once

#include "bsp.h"
#include "toy_fsr.h"

typedef struct {
    uint32_t sample_at;
    uint8_t amount, recovery_reads;
    bool has_sample;
} bsp_fsr_state_t;

uint8_t bsp_fsr_sample(bsp_fsr_state_t *state, toy_fsr_t *sensor, bsp_peripherals_t *status, uint32_t now_ms);
