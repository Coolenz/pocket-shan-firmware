#include "toy_i2s_mic.h"

#include <stdatomic.h>

#include "driver/gpio.h"
#include "driver/i2s_pdm.h"
#include "driver/i2s_std.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

enum {
    DMA_FRAMES = 480,
    READ_FRAMES = 3 * DMA_FRAMES,
    SAMPLER_STACK_BYTES = 3072,
    SAMPLER_PRIORITY = 6,
    ACTIVE_WAIT_MS = 30,
    CLOCK_RETRY_MS = 250,
    AIRFLOW_WINDOW_FRAMES = 2 * DMA_FRAMES,
    AIRFLOW_FILTER_SCALE = 1 << 12,
    AIRFLOW_LOW_DIVISOR = 32,
    AIRFLOW_DC_DIVISOR = 512,
};

static const char *TAG = "toy_i2s_mic";
static i2s_chan_handle_t rx;
static uint32_t sample_rate_hz;
static bool pdm_input;
static union {
    int32_t stereo_words[2 * READ_FRAMES];
    int16_t mono_samples[READ_FRAMES];
} frames;
static toy_i2s_mic_stats_t stats;

static _Atomic uint32_t dma_overruns;
static bool clock_running, standby_requested;
static int64_t clock_retry_at_us;
static size_t warmup_frames;
static uint32_t capture_dma_start;
static size_t capture_remaining;
static bool capture_active;
static StaticSemaphore_t capture_lock_storage;
static SemaphoreHandle_t capture_lock;
static StaticStreamBuffer_t capture_stream_storage;
static StreamBufferHandle_t capture_stream;
static uint8_t capture_fifo[32768 + 1];
static uint8_t capture_block[READ_FRAMES * TOY_I2S_MIC_PCM_BYTES];
static StaticTask_t sampler_task_storage;
static StackType_t sampler_stack[SAMPLER_STACK_BYTES];
static _Atomic(TaskHandle_t) sampler_task;

static struct {
    bool enabled, seeded;
    uint16_t sample_count;
    uint32_t low_sum, total_sum;
    int32_t low_filter, dc_filter;
    uint32_t dma_epoch;
    toy_i2s_mic_airflow_metrics_t result;
} airflow;

static void sample_task(void *arg);

// The caller holds capture_lock. Keep the sequence across stream interruptions.
static void reset_airflow_metrics(uint32_t dma_epoch)
{
    airflow.seeded = false;
    airflow.sample_count = 0;
    airflow.low_sum = 0;
    airflow.total_sum = 0;
    airflow.dma_epoch = dma_epoch;
    airflow.result.available = false;
    ++airflow.result.epoch;
    airflow.result.low = 0;
    airflow.result.total = 0;
}

static uint32_t airflow_amplitude(int32_t value)
{
    return (uint32_t)(value < 0 ? -value : value) / AIRFLOW_FILTER_SCALE;
}

static int32_t left_sample(size_t index)
{
    // Normalize to a signed, left-aligned sample for the shared PCM24 writer and meters.
    return pdm_input ? (int32_t)frames.mono_samples[index] * 65536 : frames.stereo_words[2 * index];
}

static void sample_airflow_metrics(size_t first, size_t count, uint64_t batch_end_us)
{
    for (size_t i = 0; i < count; ++i) {
        const int32_t level = (left_sample(first + i) >> 16) * AIRFLOW_FILTER_SCALE;
        if (!airflow.seeded) {
            airflow.low_filter = level;
            airflow.dc_filter = level;
            airflow.seeded = true;
        }

        airflow.low_filter += (level - airflow.low_filter) / AIRFLOW_LOW_DIVISOR;
        airflow.dc_filter += (level - airflow.dc_filter) / AIRFLOW_DC_DIVISOR;
        airflow.low_sum += airflow_amplitude(airflow.low_filter - airflow.dc_filter);
        airflow.total_sum += airflow_amplitude(level - airflow.dc_filter);

        if (++airflow.sample_count == AIRFLOW_WINDOW_FRAMES) {
            airflow.result.available = true;
            ++airflow.result.sequence;
            // Account for samples after this window that arrived in the same DMA read.
            const uint64_t trailing_us = (count - i - 1) * UINT64_C(1000000) / sample_rate_hz;
            airflow.result.sample_ms = (uint32_t)((batch_end_us > trailing_us ? batch_end_us - trailing_us : 0) / 1000);
            airflow.result.low = airflow.low_sum / AIRFLOW_WINDOW_FRAMES;
            airflow.result.total = airflow.total_sum / AIRFLOW_WINDOW_FRAMES;
            airflow.sample_count = 0;
            airflow.low_sum = 0;
            airflow.total_sum = 0;
        }
    }
}

static bool IRAM_ATTR on_dma_received(i2s_chan_handle_t channel, i2s_event_data_t *event, void *arg)
{
    TaskHandle_t task = atomic_load_explicit(&sampler_task, memory_order_acquire);
    BaseType_t woken = pdFALSE;
    if (task) {
        vTaskNotifyGiveFromISR(task, &woken);
    }
    return woken == pdTRUE;
}

static bool IRAM_ATTR on_dma_overrun(i2s_chan_handle_t channel, i2s_event_data_t *event, void *arg)
{
    atomic_fetch_add_explicit(&dma_overruns, 1, memory_order_relaxed);
    return false;
}

static esp_err_t init_microphone(int data, int ws, int clk, uint32_t sample_rate, bool pdm)
{
    if (rx) {
        return ESP_ERR_INVALID_STATE;
    }
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(pdm ? I2S_NUM_0 : I2S_NUM_AUTO, I2S_ROLE_MASTER);
    channel.dma_frame_num = DMA_FRAMES;
    esp_err_t err = i2s_new_channel(&channel, NULL, &rx);
    if (err != ESP_OK) {
        return err;
    }

    if (pdm) {
        const i2s_pdm_rx_config_t config = {
            .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(sample_rate),
            // The default mono slot is the left slot selected by the grounded L/R pin.
            .slot_cfg = I2S_PDM_RX_SLOT_PCM_FMT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
            .gpio_cfg = { .clk = clk, .din = data },
        };
        err = i2s_channel_init_pdm_rx_mode(rx, &config);
    } else {
        const i2s_std_config_t config = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {
                .mclk = I2S_GPIO_UNUSED, .bclk = clk, .ws = ws, .dout = I2S_GPIO_UNUSED, .din = data,
            },
        };
        err = i2s_channel_init_std_mode(rx, &config);
    }
    if (err == ESP_OK) {
        err = gpio_set_pull_mode(data, GPIO_PULLDOWN_ONLY);
    }
    if (err == ESP_OK) {
        capture_lock = xSemaphoreCreateMutexStatic(&capture_lock_storage);
        capture_stream = xStreamBufferCreateStatic(sizeof(capture_fifo), 1, capture_fifo, &capture_stream_storage);
        if (!capture_lock || !capture_stream) {
            err = ESP_ERR_NO_MEM;
        }
    }
    if (err == ESP_OK) {
        const i2s_event_callbacks_t callbacks = { .on_recv = on_dma_received, .on_recv_q_ovf = on_dma_overrun };
        err = i2s_channel_register_event_callback(rx, &callbacks, NULL);
    }
    if (err == ESP_OK) {
        err = i2s_channel_enable(rx);
        clock_running = err == ESP_OK;
    }
    if (err == ESP_OK) {
        sample_rate_hz = sample_rate;
        pdm_input = pdm;
        warmup_frames = pdm ? DMA_FRAMES : 0;
        TaskHandle_t task = xTaskCreateStatic(sample_task, "mic_rx", SAMPLER_STACK_BYTES, NULL, SAMPLER_PRIORITY,
                                              sampler_stack, &sampler_task_storage);
        if (task) {
            atomic_store_explicit(&sampler_task, task, memory_order_release);
            xTaskNotifyGive(task);
            return ESP_OK;
        }
        err = ESP_ERR_NO_MEM;
    }

    if (clock_running) {
        i2s_channel_disable(rx);
        clock_running = false;
    }
    i2s_del_channel(rx);
    rx = NULL;
    if (capture_stream) {
        vStreamBufferDelete(capture_stream);
        capture_stream = NULL;
    }
    if (capture_lock) {
        vSemaphoreDelete(capture_lock);
        capture_lock = NULL;
    }
    return err;
}

esp_err_t toy_i2s_mic_init(int sd, int ws, int sck, uint32_t sample_rate)
{
    return init_microphone(sd, ws, sck, sample_rate, false);
}

esp_err_t toy_i2s_mic_init_pdm(int data, int clk, uint32_t sample_rate)
{
    return init_microphone(data, I2S_GPIO_UNUSED, clk, sample_rate, true);
}

// The capture lock also serializes clock transitions with the nonblocking DMA read.
static esp_err_t set_clock(bool running)
{
    if (clock_running == running) {
        return ESP_OK;
    }
    const esp_err_t result = running ? i2s_channel_enable(rx) : i2s_channel_disable(rx);
    if (result == ESP_OK) {
        clock_running = running;
        // Discard the first block after resume. This covers the INMP441's 2^14 SCK cycles of recovery.
        warmup_frames = running ? DMA_FRAMES : 0;
        if (airflow.enabled) {
            reset_airflow_metrics(atomic_load_explicit(&dma_overruns, memory_order_relaxed));
        }
        xTaskNotifyGive(atomic_load_explicit(&sampler_task, memory_order_relaxed));
    }
    return result;
}

// The caller holds capture_lock and there is no active capture.
static esp_err_t apply_standby_clock(void)
{
    const esp_err_t result = set_clock(!standby_requested);
    clock_retry_at_us = result == ESP_OK ? 0 : esp_timer_get_time() + CLOCK_RETRY_MS * 1000;
    return result;
}

void toy_i2s_mic_set_standby(bool standby)
{
    if (!rx) {
        return;
    }
    esp_err_t result = ESP_OK;
    xSemaphoreTake(capture_lock, portMAX_DELAY);
    if (standby_requested != standby) {
        standby_requested = standby;
        if (!capture_active) {
            result = apply_standby_clock();
        }
    }
    xSemaphoreGive(capture_lock);
    if (result != ESP_OK) {
        xTaskNotifyGive(atomic_load_explicit(&sampler_task, memory_order_relaxed));
        ESP_LOGW(TAG, "Microphone %s failed: %s", standby ? "standby" : "resume", esp_err_to_name(result));
    }
}

bool toy_i2s_mic_in_standby(void)
{
    if (!rx) {
        return false;
    }
    xSemaphoreTake(capture_lock, portMAX_DELAY);
    const bool standby = !clock_running;
    xSemaphoreGive(capture_lock);
    return standby;
}

esp_err_t toy_i2s_mic_record_begin(size_t count)
{
    if (!rx || count == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(capture_lock, portMAX_DELAY);
    if (capture_active || xStreamBufferReset(capture_stream) != pdPASS) {
        xSemaphoreGive(capture_lock);
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t result = set_clock(true);
    if (result != ESP_OK) {
        xSemaphoreGive(capture_lock);
        return result;
    }
    capture_dma_start = atomic_load_explicit(&dma_overruns, memory_order_relaxed);
    capture_active = true;
    clock_retry_at_us = 0;
    capture_remaining = count;
    stats.capture_fault = TOY_I2S_MIC_FAULT_NONE;
    xSemaphoreGive(capture_lock);
    return ESP_OK;
}

size_t toy_i2s_mic_record_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms)
{
    if (!capture_stream || !pcm || !capacity || capacity > SIZE_MAX / TOY_I2S_MIC_PCM_BYTES) {
        return 0;
    }
    return xStreamBufferReceive(capture_stream, pcm, capacity * TOY_I2S_MIC_PCM_BYTES,
                                pdMS_TO_TICKS(timeout_ms)) / TOY_I2S_MIC_PCM_BYTES;
}

// Capture state and diagnostics are only modified under capture_lock.
static void fail_capture(toy_i2s_mic_fault_t fault)
{
    stats.capture_fault = fault;
    capture_remaining = 0;
}

static void check_capture_dma(void)
{
    if (capture_remaining && atomic_load_explicit(&dma_overruns, memory_order_relaxed) != capture_dma_start) {
        fail_capture(TOY_I2S_MIC_FAULT_DMA_OVERRUN);
    }
}

esp_err_t toy_i2s_mic_record_end(void)
{
    if (!rx) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(capture_lock, portMAX_DELAY);
    if (!capture_active) {
        xSemaphoreGive(capture_lock);
        return ESP_ERR_INVALID_STATE;
    }
    check_capture_dma();
    esp_err_t result = ESP_OK;
    if (stats.capture_fault != TOY_I2S_MIC_FAULT_NONE) {
        result = ESP_ERR_INVALID_RESPONSE;
    } else if (capture_remaining != 0) {
        result = ESP_ERR_INVALID_SIZE;
    }
    capture_remaining = 0;
    capture_active = false;
    const esp_err_t clock_result = standby_requested ? apply_standby_clock() : ESP_OK;
    xSemaphoreGive(capture_lock);
    if (clock_result != ESP_OK) {
        xTaskNotifyGive(atomic_load_explicit(&sampler_task, memory_order_relaxed));
        ESP_LOGW(TAG, "Microphone standby after recording failed: %s", esp_err_to_name(clock_result));
    }
    return result;
}

static void capture_frames(size_t first, size_t count)
{
    if (!capture_remaining) {
        return;
    }
    const size_t take = count < capture_remaining ? count : capture_remaining;
    const size_t bytes = take * TOY_I2S_MIC_PCM_BYTES;
    if (xStreamBufferSpacesAvailable(capture_stream) < bytes) {
        ++stats.fifo_overruns;
        fail_capture(TOY_I2S_MIC_FAULT_FIFO_OVERRUN);
        return;
    }

    // The Philips I²S input has 24 native bits, and PDM-to-PCM has 16 bits plus a zero low byte.
    for (size_t i = 0; i < take; ++i) {
        const uint32_t sample = (uint32_t)left_sample(first + i) >> 8;
        uint8_t *pcm = capture_block + i * TOY_I2S_MIC_PCM_BYTES;
        pcm[0] = sample;
        pcm[1] = sample >> 8;
        pcm[2] = sample >> 16;
    }
    if (xStreamBufferSend(capture_stream, capture_block, bytes, 0) != bytes) {
        ++stats.fifo_overruns;
        fail_capture(TOY_I2S_MIC_FAULT_FIFO_OVERRUN);
        return;
    }
    capture_remaining -= take;
}

// Called with capture_lock held by the sampler task.
static size_t drain_dma(void)
{
    size_t got = 0;
    const size_t frame_bytes = pdm_input ? sizeof(frames.mono_samples[0]) : 2 * sizeof(frames.stereo_words[0]);
    const size_t read_bytes = READ_FRAMES * frame_bytes;
    // A nonblocking read may return a partial DMA buffer and ESP_ERR_TIMEOUT.
    const esp_err_t result = i2s_channel_read(rx, &frames, read_bytes, &got, 0);
    check_capture_dma();
    if ((result != ESP_OK && result != ESP_ERR_TIMEOUT) || got > read_bytes || got % frame_bytes != 0) {
        ++stats.read_errors;
        if (airflow.enabled) {
            reset_airflow_metrics(atomic_load_explicit(&dma_overruns, memory_order_relaxed));
        }
        if (capture_remaining) {
            fail_capture(TOY_I2S_MIC_FAULT_READ_ERROR);
        }
        return 0;
    }
    const size_t read_frames = got / frame_bytes;
    const uint64_t batch_end_us = airflow.enabled && read_frames ? (uint64_t)esp_timer_get_time() : 0;
    const size_t skip = read_frames < warmup_frames ? read_frames : warmup_frames;
    warmup_frames -= skip;
    const size_t count = read_frames - skip;
    if (count != 0) {
        capture_frames(skip, count);
    }
    if (airflow.enabled) {
        const uint32_t dma_epoch = atomic_load_explicit(&dma_overruns, memory_order_relaxed);
        if (dma_epoch != airflow.dma_epoch) {
            // Discard the batch in which the DMA stream may have jumped.
            reset_airflow_metrics(dma_epoch);
        } else {
            sample_airflow_metrics(skip, count, batch_end_us);
        }
    }
    stats.samples += count;
    for (size_t i = 0; i < count; ++i) {
        const int32_t sample = left_sample(skip + i);
        stats.nonzero += ((uint32_t)sample >> 8) != 0;
        const int32_t pcm16 = sample >> 16;
        const uint16_t amplitude = pcm16 < 0 ? -pcm16 : pcm16;
        if (amplitude > stats.peak) {
            stats.peak = amplitude;
        }
    }
    return read_frames;
}

static void sample_task(void *arg)
{
    const TickType_t timeout_ticks = pdMS_TO_TICKS(ACTIVE_WAIT_MS);
    const TickType_t active_wait = timeout_ticks > 0 ? timeout_ticks : 1;
    for (;;) {
        xSemaphoreTake(capture_lock, portMAX_DELAY);
        if (!capture_active && clock_retry_at_us && esp_timer_get_time() >= clock_retry_at_us) {
            apply_standby_clock();
        }
        const bool running = clock_running;
        TickType_t wait = running ? active_wait : portMAX_DELAY;
        if (!running && clock_retry_at_us) {
            const int64_t remaining_us = clock_retry_at_us - esp_timer_get_time();
            const TickType_t ticks = remaining_us > 0 ? pdMS_TO_TICKS((remaining_us + 999) / 1000) : 0;
            wait = ticks > 0 ? ticks : 1;
        }
        const size_t read_frames = running ? drain_dma() : 0;
        xSemaphoreGive(capture_lock);
        if (read_frames < READ_FRAMES) {
            // IDF invokes on_recv before enqueueing the DMA buffer. An unpinned worker may wake
            // before it is available, so keep a bounded wait while the clock runs.
            ulTaskNotifyTake(pdTRUE, wait);
        }
    }
}

toy_i2s_mic_stats_t toy_i2s_mic_stats(void)
{
    if (!capture_lock) {
        return (toy_i2s_mic_stats_t){0};
    }
    xSemaphoreTake(capture_lock, portMAX_DELAY);
    toy_i2s_mic_stats_t result = stats;
    result.dma_overruns = atomic_load_explicit(&dma_overruns, memory_order_relaxed);
    stats.peak = 0;
    xSemaphoreGive(capture_lock);
    return result;
}

void toy_i2s_mic_enable_airflow_metrics(void)
{
    if (!capture_lock) {
        return;
    }
    xSemaphoreTake(capture_lock, portMAX_DELAY);
    if (!airflow.enabled) {
        reset_airflow_metrics(atomic_load_explicit(&dma_overruns, memory_order_relaxed));
        airflow.enabled = true;
    }
    xSemaphoreGive(capture_lock);
}

toy_i2s_mic_airflow_metrics_t toy_i2s_mic_airflow_metrics(void)
{
    if (!capture_lock) {
        return (toy_i2s_mic_airflow_metrics_t){0};
    }
    xSemaphoreTake(capture_lock, portMAX_DELAY);
    toy_i2s_mic_airflow_metrics_t result = airflow.result;
    if (airflow.enabled && atomic_load_explicit(&dma_overruns, memory_order_relaxed) != airflow.dma_epoch) {
        result = (toy_i2s_mic_airflow_metrics_t){ .sequence = result.sequence, .epoch = result.epoch };
    }
    xSemaphoreGive(capture_lock);
    return result;
}
