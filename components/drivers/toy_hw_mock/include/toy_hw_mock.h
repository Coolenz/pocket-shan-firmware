#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool nose_pressed;
    int16_t pressure_pa;
    uint8_t squeeze;
    uint8_t battery;
} toy_hw_input_t;

typedef struct {
    uint8_t red, green, blue;
    uint8_t brightness;
    uint8_t halo;
    bool motor;
} toy_hw_output_t;

void toy_hw_mock_init(void);
toy_hw_input_t toy_hw_mock_read(uint32_t now_ms);
void toy_hw_mock_write(const toy_hw_output_t *output);
void toy_hw_mock_press_nose(void);
void toy_hw_mock_blow(uint32_t now_ms, int16_t pressure_pa, uint16_t duration_ms);
void toy_hw_mock_squeeze(uint8_t amount);
