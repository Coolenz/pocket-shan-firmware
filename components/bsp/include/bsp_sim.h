#pragma once

#include <stdbool.h>
#include <stdint.h>

bool bsp_sim_available(void);
void bsp_sim_press_nose(void);
void bsp_sim_blow(uint32_t now_ms, int16_t pressure_pa, uint16_t duration_ms);
void bsp_sim_squeeze(uint8_t amount);
