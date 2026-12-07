#pragma once

#include "bsp.h"
#include "toy_ws2812.h"

// Brightness and halo are percentages. The output array holds one pixel per LED.
void bsp_light_render(const bsp_outputs_t *output, bsp_led_layout_t layout, unsigned ring_origin,
                      unsigned count, toy_ws2812_pixel_t *pixels);
