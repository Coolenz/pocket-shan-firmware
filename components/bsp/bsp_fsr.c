#include "bsp_fsr.h"

enum { FSR_HOLD_MS = 100, FSR_RECOVERY_READS = 3 };

uint8_t bsp_fsr_sample(bsp_fsr_state_t *state, toy_fsr_t *sensor, bsp_peripherals_t *status, uint32_t now_ms)
{
    if (!status->fsr_ready) {
        status->fsr_sample_valid = false;
        *state = (bsp_fsr_state_t){0};
        return 0;
    }
    if (state->has_sample && now_ms - state->sample_at >= FSR_HOLD_MS) {
        state->has_sample = false;
        state->amount = 0;
        // After a long gap, the driver's median must be based on fresh readings.
        state->recovery_reads = FSR_RECOVERY_READS;
    }

    uint8_t amount;
    status->fsr_sample_valid = toy_fsr_read(sensor, &amount, &status->fsr_raw) == ESP_OK;
    if (status->fsr_sample_valid) {
        state->has_sample = true;
        state->sample_at = now_ms;
        if (state->recovery_reads != 0) {
            --state->recovery_reads;
        }
        if (state->recovery_reads == 0) {
            state->amount = amount;
        }
    } else if (state->recovery_reads != 0) {
        state->recovery_reads = FSR_RECOVERY_READS;
    }
    return state->amount;
}
