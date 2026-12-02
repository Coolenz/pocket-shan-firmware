#include "toy_i2s_mic.h"

#include <stdatomic.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"

enum { DMA_FRAMES = 480, READ_FRAMES = 3 * DMA_FRAMES };

static i2s_chan_handle_t rx;
static int32_t frames[2 * READ_FRAMES];
static toy_i2s_mic_stats_t stats;

static atomic_uint dma_drops;
static unsigned capture_dma_start;
static size_t capture_remaining;
static esp_err_t capture_error;
static StaticSemaphore_t capture_lock_storage;
static SemaphoreHandle_t capture_lock;
static StaticStreamBuffer_t capture_stream_storage;
static StreamBufferHandle_t capture_stream;
static uint8_t capture_fifo[32768 + 1];
static uint8_t capture_block[READ_FRAMES * TOY_I2S_MIC_PCM_BYTES];

static bool on_dma_overrun(i2s_chan_handle_t channel, i2s_event_data_t *event, void *arg)
{
    atomic_fetch_add_explicit(&dma_drops, 1, memory_order_relaxed);
    return false;
}

esp_err_t toy_i2s_mic_init(int sd, int ws, int sck, uint32_t sample_rate)
{
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    channel.dma_frame_num = DMA_FRAMES;
    esp_err_t err = i2s_new_channel(&channel, NULL, &rx);
    if (err != ESP_OK) {
        return err;
    }

    const i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED, .bclk = sck, .ws = ws, .dout = I2S_GPIO_UNUSED, .din = sd,
        },
    };
    err = i2s_channel_init_std_mode(rx, &config);
    if (err == ESP_OK) {
        err = gpio_set_pull_mode(sd, GPIO_PULLDOWN_ONLY);
    }
    if (err == ESP_OK) {
        const i2s_event_callbacks_t callbacks = { .on_recv_q_ovf = on_dma_overrun };
        err = i2s_channel_register_event_callback(rx, &callbacks, NULL);
    }
    if (err == ESP_OK) {
        err = i2s_channel_enable(rx);
    }
    if (err != ESP_OK) {
        i2s_del_channel(rx);
        rx = NULL;
        return err;
    }
    capture_lock = xSemaphoreCreateMutexStatic(&capture_lock_storage);
    capture_stream = xStreamBufferCreateStatic(sizeof(capture_fifo), 1, capture_fifo, &capture_stream_storage);
    return err;
}

esp_err_t toy_i2s_mic_record_begin(size_t count)
{
    if (!rx || count == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(capture_lock, portMAX_DELAY);
    xStreamBufferReset(capture_stream);
    capture_dma_start = atomic_load_explicit(&dma_drops, memory_order_relaxed);
    capture_remaining = count;
    capture_error = ESP_OK;
    xSemaphoreGive(capture_lock);
    return ESP_OK;
}

size_t toy_i2s_mic_record_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms)
{
    return xStreamBufferReceive(capture_stream, pcm, capacity * TOY_I2S_MIC_PCM_BYTES,
                                pdMS_TO_TICKS(timeout_ms)) / TOY_I2S_MIC_PCM_BYTES;
}

esp_err_t toy_i2s_mic_record_end(void)
{
    xSemaphoreTake(capture_lock, portMAX_DELAY);
    esp_err_t result = capture_error;
    if (result == ESP_OK && capture_remaining != 0) {
        result = ESP_ERR_INVALID_SIZE;
    }
    capture_remaining = 0;
    xSemaphoreGive(capture_lock);
    return result;
}

static void capture_frames(size_t count)
{
    xSemaphoreTake(capture_lock, portMAX_DELAY);
    if (capture_remaining) {
        const size_t take = count < capture_remaining ? count : capture_remaining;
        const size_t bytes = take * TOY_I2S_MIC_PCM_BYTES;
        if (atomic_load_explicit(&dma_drops, memory_order_relaxed) != capture_dma_start ||
            xStreamBufferSpacesAvailable(capture_stream) < bytes) {
            capture_error = ESP_ERR_INVALID_SIZE;
            capture_remaining = 0;
        } else {
            // INMP441 sends 24 valid bits followed by eight unused clocks in the left slot.
            for (size_t i = 0; i < take; ++i) {
                const uint32_t sample = (uint32_t)frames[2 * i] >> 8;
                uint8_t *pcm = capture_block + i * TOY_I2S_MIC_PCM_BYTES;
                pcm[0] = sample;
                pcm[1] = sample >> 8;
                pcm[2] = sample >> 16;
            }
            xStreamBufferSend(capture_stream, capture_block, bytes, 0);
            capture_remaining -= take;
        }
    }
    xSemaphoreGive(capture_lock);
}

void toy_i2s_mic_poll(void)
{
    if (!rx) {
        return;
    }
    size_t got = 0;
    // A nonblocking read may return a partial DMA buffer and ESP_ERR_TIMEOUT.
    i2s_channel_read(rx, frames, sizeof(frames), &got, 0);
    const size_t count = got / (2 * sizeof(frames[0]));
    if (count != 0) {
        capture_frames(count);
    }
    stats.samples += count;
    for (size_t i = 0; i < count; ++i) {
        const int32_t sample = frames[2 * i];  // Left slot, selected by L/R tied low.
        stats.nonzero += ((uint32_t)sample >> 8) != 0;
        const int32_t pcm16 = sample >> 16;
        const uint16_t amplitude = pcm16 < 0 ? -pcm16 : pcm16;
        if (amplitude > stats.peak) {
            stats.peak = amplitude;
        }
    }
}

toy_i2s_mic_stats_t toy_i2s_mic_stats(void)
{
    const toy_i2s_mic_stats_t result = stats;
    stats.peak = 0;
    return result;
}
