#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/rmt_types.h"
#include "esp_err.h"

enum { TOY_WS2812_MAX_LEDS = 32, TOY_WS2812_BYTES_PER_LED = 3 };

typedef struct {
    uint8_t red, green, blue;
} toy_ws2812_pixel_t;

// Keep the zero-initialized instance alive and serialize calls from one task.
typedef struct {
    rmt_channel_handle_t channel;
    rmt_encoder_handle_t encoder;
    unsigned count;
    bool pending;
    uint8_t pixels[TOY_WS2812_MAX_LEDS * TOY_WS2812_BYTES_PER_LED];
} toy_ws2812_t;

esp_err_t toy_ws2812_init(toy_ws2812_t *strip, int gpio, unsigned count);

// Set one color across the strip. Brightness is a percentage from 0 to 100.
esp_err_t toy_ws2812_set(toy_ws2812_t *strip, uint8_t red, uint8_t green, uint8_t blue, uint8_t brightness);

// Send a complete frame of RGB intensities from 0 to 255. Count must match the initialized strip.
esp_err_t toy_ws2812_set_pixels(toy_ws2812_t *strip, const toy_ws2812_pixel_t *pixels, size_t count);
