#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t bsp_sdp31_init(int sda, int scl, uint8_t address, bool invert);
void bsp_sdp31_set_standby(bool standby);
bool bsp_sdp31_read(int16_t *pressure_pa, uint32_t *sample_ms);
