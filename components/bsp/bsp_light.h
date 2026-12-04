#pragma once

#include "bsp.h"
#include "toy_ws2812.h"

typedef enum {
    BSP_LIGHT_UNIFORM,
    BSP_LIGHT_RING,
    BSP_LIGHT_GRID,
} bsp_light_layout_t;

// Brightness and halo are percentages. The output array holds one pixel per LED.
void bsp_light_render(const bsp_outputs_t *output, bsp_light_layout_t layout, unsigned ring_origin,
                      unsigned count, toy_ws2812_pixel_t *pixels);
