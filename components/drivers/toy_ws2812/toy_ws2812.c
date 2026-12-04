#include "toy_ws2812.h"

#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "soc/soc_caps.h"

enum {
    RESOLUTION_HZ = 20000000,
    TICKS_PER_BIT = 25,
    ZERO_HIGH_TICKS = 7,
    ONE_HIGH_TICKS = 13,
    RESET_HALF_TICKS = 3200,  // Two low intervals total 320 us, above the WS2812B-V5 minimum.
    RMT_MIN_SYMBOLS = 64,
    SEND_TIMEOUT_MS = 20,
};

RMT_ENCODER_FUNC_ATTR
static size_t encode_pixels(const void *data, size_t length, size_t written, size_t space,
                            rmt_symbol_word_t *symbols, bool *done, void *arg)
{
    (void)arg;
    if (!space) {
        return 0;
    }
    const uint8_t *bytes = data;
    const size_t bit_count = length * 8;
    size_t produced = 0;
    while (written < bit_count && produced < space) {
        const bool bit = bytes[written / 8] & (0x80 >> (written % 8));
        const unsigned high = bit ? ONE_HIGH_TICKS : ZERO_HIGH_TICKS;
        symbols[produced++] = (rmt_symbol_word_t){ .level0 = 1, .duration0 = high, .duration1 = TICKS_PER_BIT - high };
        ++written;
    }
    if (written == bit_count && produced < space) {
        symbols[produced++] = (rmt_symbol_word_t){ .duration0 = RESET_HALF_TICKS, .duration1 = RESET_HALF_TICKS };
        *done = true;
    }
    return produced;
}

static void cleanup_init(toy_ws2812_t *strip, bool enabled)
{
    strip->count = 0;
    if (strip->channel) {
        esp_err_t result = enabled ? rmt_disable(strip->channel) : ESP_OK;
        if (result == ESP_OK) {
            result = rmt_del_channel(strip->channel);
        }
        if (result != ESP_OK) {
            // Preserve the encoder and its payload if the channel could not be stopped.
            ESP_LOGW("toy_ws2812", "RMT channel cleanup failed: %s", esp_err_to_name(result));
            return;
        }
        strip->channel = NULL;
    }
    rmt_del_encoder(strip->encoder);
    *strip = (toy_ws2812_t){0};
}

esp_err_t toy_ws2812_init(toy_ws2812_t *strip, int gpio, unsigned count)
{
    if (!strip || count == 0 || count > TOY_WS2812_MAX_LEDS ||
        gpio < 0 || gpio >= GPIO_PIN_COUNT || !GPIO_IS_VALID_OUTPUT_GPIO(gpio)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strip->channel || strip->encoder) {
        return ESP_ERR_INVALID_STATE;
    }

    const rmt_simple_encoder_config_t encoder = { .callback = encode_pixels, .min_chunk_size = 1 };
    esp_err_t result = rmt_new_simple_encoder(&encoder, &strip->encoder);
    if (result != ESP_OK) {
        return result;
    }
    rmt_tx_channel_config_t channel = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .gpio_num = gpio,
        .resolution_hz = RESOLUTION_HZ,
        .mem_block_symbols = RMT_MIN_SYMBOLS,
        .trans_queue_depth = 1,
    };
#if SOC_RMT_SUPPORT_DMA
    // Allocate room for a full frame, reset, and driver EOF before transmission starts.
    size_t frame_symbols = count * TOY_WS2812_BYTES_PER_LED * 8 + 2;
    if (frame_symbols > RMT_MIN_SYMBOLS) {
        channel.mem_block_symbols = (frame_symbols + 15) & ~(size_t)15;
    }
    channel.flags.with_dma = true;
#endif
    result = rmt_new_tx_channel(&channel, &strip->channel);
    if (result == ESP_OK) {
        result = rmt_enable(strip->channel);
        if (result == ESP_OK) {
            strip->count = count;
            result = toy_ws2812_set(strip, 0, 0, 0, 0);
            if (result == ESP_OK) {
                return ESP_OK;
            }
            cleanup_init(strip, true);
            return result;
        }
    }
    cleanup_init(strip, false);
    return result;
}

static esp_err_t prepare_frame(toy_ws2812_t *strip, size_t count)
{
    if (!strip->count) {
        return ESP_ERR_INVALID_STATE;
    }
    if (count != strip->count) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strip->pending) {
        // A timed-out transmit may still be using this instance's pixel buffer.
        const esp_err_t result = rmt_tx_wait_all_done(strip->channel, 0);
        if (result != ESP_OK) {
            return result;
        }
        strip->pending = false;
    }
    return ESP_OK;
}

static void write_pixel(toy_ws2812_t *strip, size_t index, toy_ws2812_pixel_t pixel)
{
    uint8_t *grb = strip->pixels + index * TOY_WS2812_BYTES_PER_LED;
    grb[0] = pixel.green;
    grb[1] = pixel.red;
    grb[2] = pixel.blue;
}

static esp_err_t send_frame(toy_ws2812_t *strip)
{
    const rmt_transmit_config_t config = { .flags.queue_nonblocking = true };
    esp_err_t result = rmt_transmit(strip->channel, strip->encoder, strip->pixels,
                                    strip->count * TOY_WS2812_BYTES_PER_LED, &config);
    if (result == ESP_OK) {
        result = rmt_tx_wait_all_done(strip->channel, SEND_TIMEOUT_MS);
        strip->pending = result != ESP_OK;
    }
    return result;
}

static uint8_t scale_color(uint8_t channel, uint8_t brightness)
{
    return (channel * brightness + 50) / 100;
}

esp_err_t toy_ws2812_set(toy_ws2812_t *strip, uint8_t red, uint8_t green, uint8_t blue, uint8_t brightness)
{
    if (!strip || brightness > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t result = prepare_frame(strip, strip->count);
    if (result != ESP_OK) {
        return result;
    }
    const toy_ws2812_pixel_t pixel = {
        .red = scale_color(red, brightness),
        .green = scale_color(green, brightness),
        .blue = scale_color(blue, brightness),
    };
    for (size_t i = 0; i < strip->count; ++i) {
        write_pixel(strip, i, pixel);
    }
    return send_frame(strip);
}

esp_err_t toy_ws2812_set_pixels(toy_ws2812_t *strip, const toy_ws2812_pixel_t *pixels, size_t count)
{
    if (!strip || !pixels) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t result = prepare_frame(strip, count);
    if (result != ESP_OK) {
        return result;
    }
    for (size_t i = 0; i < count; ++i) {
        write_pixel(strip, i, pixels[i]);
    }
    return send_frame(strip);
}
