#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_pdm.h"
#include "driver/i2s_std.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "toy_i2s_mic.h"

enum { DMA_FRAMES = 480, BURST_FRAMES = 4 * DMA_FRAMES };
enum init_failure { NO_FAILURE, CLOCK_FAILURE, CALLBACK_FAILURE, TASK_FAILURE };

static struct mic_test_channel { bool running; } channel;
static i2s_event_callbacks_t dma_callbacks;
static void *dma_callback_arg;
static TaskHandle_t worker;
static SemaphoreHandle_t mutex;
static unsigned notifications;
static bool in_worker, in_isr;
static enum init_failure init_failure;
static unsigned disables, channel_deletes, reads;
static bool clock_retry_test, pdm_test;
static unsigned enable_attempts, disable_attempts, fail_enables, fail_disables;
static bool fifo_full, fifo_short_send, fifo_reader_waiting, fail_read, misalign_read;
static size_t available_frames, next_frame;
static uint64_t clock_us;
static int32_t dma_words[2 * BURST_FRAMES];
static int16_t dma_pdm[BURST_FRAMES];
static jmp_buf stopped;
static void run_board_step(TickType_t ticks);
static void run_pdm_step(void);

int64_t esp_timer_get_time(void)
{
    assert(!in_isr && mutex->locked);
    return (int64_t)clock_us;
}

const char *esp_err_to_name(esp_err_t error)
{
    (void)error;
    return "fake driver error";
}

void mic_test_warn(const char *tag, const char *format, ...)
{
    (void)tag;
    (void)format;
}

esp_err_t gpio_set_pull_mode(int pin, int mode)
{
    assert(pin == (pdm_test ? 8 : 4) && mode == GPIO_PULLDOWN_ONLY);
    return ESP_OK;
}

esp_err_t i2s_new_channel(const i2s_chan_config_t *config, i2s_chan_handle_t *tx, i2s_chan_handle_t *rx)
{
    assert(config->dma_frame_num == DMA_FRAMES && tx == NULL);
    assert(config->port == (pdm_test ? I2S_NUM_0 : I2S_NUM_AUTO));
    *rx = &channel;
    return ESP_OK;
}

esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t handle, const i2s_std_config_t *config)
{
    assert(!pdm_test && handle == &channel);
    assert(config->clk_cfg.sample_rate == 48000);
    assert(config->slot_cfg.philips && config->slot_cfg.data_width == 32 &&
           config->slot_cfg.mode == I2S_SLOT_MODE_STEREO);
    assert(config->gpio_cfg.din == 4 && config->gpio_cfg.bclk == 5 && config->gpio_cfg.ws == 6);
    return ESP_OK;
}

esp_err_t i2s_channel_init_pdm_rx_mode(i2s_chan_handle_t handle, const i2s_pdm_rx_config_t *config)
{
    assert(pdm_test && handle == &channel);
    assert(config->clk_cfg.sample_rate == 48000 && config->clk_cfg.downsampling == I2S_PDM_DSR_8S);
    assert(config->slot_cfg.data_width == 16 && config->slot_cfg.mode == I2S_SLOT_MODE_MONO);
    assert(config->slot_cfg.mask == I2S_PDM_SLOT_LEFT);
    assert(config->gpio_cfg.din == 8 && config->gpio_cfg.clk == 9);
    return ESP_OK;
}

esp_err_t i2s_channel_register_event_callback(i2s_chan_handle_t handle,
                                             const i2s_event_callbacks_t *callbacks, void *arg)
{
    assert(handle == &channel && callbacks->on_recv && callbacks->on_recv_q_ovf);
    dma_callbacks = *callbacks;
    dma_callback_arg = arg;
    return init_failure == CALLBACK_FAILURE ? ESP_FAIL : ESP_OK;
}

esp_err_t i2s_channel_enable(i2s_chan_handle_t handle)
{
    assert(handle == &channel && !channel.running);
    if (worker) assert(mutex->locked);
    ++enable_attempts;
    if (init_failure == CLOCK_FAILURE) return ESP_FAIL;
    if (fail_enables) {
        --fail_enables;
        return ESP_FAIL;
    }
    channel.running = true;
    return ESP_OK;
}

esp_err_t i2s_channel_disable(i2s_chan_handle_t handle)
{
    assert(handle == &channel && channel.running);
    if (worker) assert(mutex->locked);
    ++disable_attempts;
    if (fail_disables) {
        --fail_disables;
        return ESP_FAIL;
    }
    channel.running = false;
    ++disables;
    return ESP_OK;
}

esp_err_t i2s_del_channel(i2s_chan_handle_t handle)
{
    assert(handle == &channel && !channel.running);
    ++channel_deletes;
    return ESP_OK;
}

esp_err_t i2s_channel_read(i2s_chan_handle_t handle, void *output, size_t size, size_t *read, unsigned ticks)
{
    assert(handle == &channel && channel.running && in_worker && !in_isr);
    assert(mutex->locked && ticks == 0);
    if (fail_read) {
        *read = 0;
        available_frames = 0;
        ++reads;
        fail_read = false;
        return ESP_FAIL;
    }
    const size_t stride = pdm_test ? sizeof(dma_pdm[0]) : 2 * sizeof(dma_words[0]);
    const size_t capacity = size / stride;
    const size_t samples = available_frames < capacity ? available_frames : capacity;
    *read = samples * stride;
    if (pdm_test) {
        assert(capacity == 3 * DMA_FRAMES);
        memcpy(output, dma_pdm + next_frame, *read);
    } else {
        memcpy(output, dma_words + 2 * next_frame, *read);
    }
    available_frames -= samples;
    next_frame += samples;
    ++reads;
    if (misalign_read) {
        assert(*read < size);
        ((uint8_t *)output)[(*read)++] = 0x34;
        misalign_read = false;
    }
    return samples == capacity ? ESP_OK : ESP_ERR_TIMEOUT;
}

SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *storage)
{
    assert(storage);
    storage->locked = false;
    mutex = storage;
    return storage;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t ticks)
{
    (void)ticks;
    assert(semaphore == mutex && !semaphore->locked && !in_isr);
    semaphore->locked = true;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore)
{
    assert(semaphore == mutex && semaphore->locked && !in_isr);
    semaphore->locked = false;
    return pdTRUE;
}

void vSemaphoreDelete(SemaphoreHandle_t semaphore)
{
    assert(semaphore == mutex && !semaphore->locked);
    mutex = NULL;
}

StreamBufferHandle_t xStreamBufferCreateStatic(size_t capacity, size_t trigger, uint8_t *data,
                                               StaticStreamBuffer_t *stream)
{
    assert(trigger > 0 && capacity > 3 * BURST_FRAMES);
    *stream = (StaticStreamBuffer_t){ .data = data, .capacity = capacity - 1 };
    return stream;
}

BaseType_t xStreamBufferReset(StreamBufferHandle_t stream)
{
    assert(mutex->locked);
    if (fifo_reader_waiting) return pdFALSE;
    stream->used = 0;
    return pdPASS;
}

size_t xStreamBufferReceive(StreamBufferHandle_t stream, void *data, size_t capacity, TickType_t ticks)
{
    assert(!in_worker && !in_isr);
    assert(ticks == 0);
    const size_t count = capacity < stream->used ? capacity : stream->used;
    memcpy(data, stream->data, count);
    stream->used -= count;
    memmove(stream->data, stream->data + count, stream->used);
    return count;
}

size_t xStreamBufferSpacesAvailable(StreamBufferHandle_t stream)
{
    assert(mutex->locked && in_worker && !in_isr);
    return fifo_full ? 0 : stream->capacity - stream->used;
}

size_t xStreamBufferSend(StreamBufferHandle_t stream, const void *data, size_t bytes, TickType_t ticks)
{
    assert(ticks == 0 && bytes <= xStreamBufferSpacesAvailable(stream));
    if (fifo_short_send) {
        assert(bytes >= TOY_I2S_MIC_PCM_BYTES);
        bytes -= TOY_I2S_MIC_PCM_BYTES;
        fifo_short_send = false;
    }
    memcpy(stream->data + stream->used, data, bytes);
    stream->used += bytes;
    return bytes;
}

void vStreamBufferDelete(StreamBufferHandle_t stream)
{
    assert(stream && !stream->used);
}

TaskHandle_t xTaskCreateStatic(TaskFunction_t entry, const char *name, uint32_t depth, void *arg,
                               UBaseType_t priority, StackType_t *stack, StaticTask_t *storage)
{
    assert(!worker && entry && name && depth && priority > 5 && stack && storage);
    if (init_failure == TASK_FAILURE) return NULL;
    *storage = (StaticTask_t){ entry, arg };
    worker = storage;
    return worker;
}

BaseType_t xTaskNotifyGive(TaskHandle_t task)
{
    assert(task && task == worker && !in_isr);
    ++notifications;
    return pdPASS;
}

void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t *woken)
{
    assert(task && task == worker && in_isr);
    ++notifications;
    if (woken) *woken = pdTRUE;
}

uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks)
{
    assert(in_worker && !mutex->locked && !in_isr && clear == pdTRUE);
    if (channel.running) {
        assert(ticks > 0 && ticks <= pdMS_TO_TICKS(30));
    } else {
        assert(ticks == portMAX_DELAY || (clock_retry_test && ticks > 0 && ticks <= pdMS_TO_TICKS(250)));
    }
    if (!notifications) {
        in_worker = false;
        if (pdm_test) {
            run_pdm_step();
        } else {
            run_board_step(ticks);
        }
        in_worker = true;
        // A finite active wait can expire without a notification. Standby cannot.
        assert(ticks != portMAX_DELAY || notifications > 0);
    }
    const unsigned pending = notifications;
    notifications = 0;
    return pending;
}

static void receive_frames(const uint32_t *left, size_t left_count, size_t frames, bool notify)
{
    assert(!available_frames && channel.running && frames <= BURST_FRAMES && left_count > 0);
    clock_us += frames * UINT64_C(1000000) / 48000;
    for (size_t i = 0; i < frames; ++i) {
        // The right slot and unused low bits are purposefully unlike the left PCM.
        dma_words[2 * i] = (int32_t)((left[i % left_count] << 8) | 0xa5u);
        dma_words[2 * i + 1] = (int32_t)(i % 2 ? 0x8765435au : 0x7766555au);
    }
    next_frame = 0;
    if (notify) {
        i2s_event_data_t event = { .size = frames * 2 * sizeof(dma_words[0]) };
        in_isr = true;
        assert(dma_callbacks.on_recv(&channel, &event, dma_callback_arg));
        in_isr = false;
    }
    // ESP-IDF enqueues the completed DMA block after calling on_recv.
    available_frames = frames;
}

static const uint32_t full_left[] = { 0x123456, 0xfedcba, 0x800000, 0x000001 };
static const uint32_t silence[] = { 0 };
static const uint8_t exact_pcm[] = {
    0x56, 0x34, 0x12, 0xba, 0xdc, 0xfe, 0x00, 0x00, 0x80, 0x01, 0x00, 0x00,
};
static unsigned next_step, standby_reads, burst_reads;
static uint32_t mic_epoch;

static void overrun_dma(void)
{
    in_isr = true;
    dma_callbacks.on_recv_q_ovf(&channel, NULL, dma_callback_arg);
    in_isr = false;
}

static void expect_faults(uint32_t dma, uint32_t fifo, uint32_t read_errors, toy_i2s_mic_fault_t fault)
{
    const toy_i2s_mic_stats_t stats = toy_i2s_mic_stats();
    assert(stats.dma_overruns == dma && stats.fifo_overruns == fifo && stats.read_errors == read_errors);
    assert(stats.capture_fault == fault);
}

static toy_i2s_mic_airflow_metrics_t expect_airflow_window(uint32_t sequence, bool available)
{
    const toy_i2s_mic_airflow_metrics_t metrics = toy_i2s_mic_airflow_metrics();
    assert(metrics.sequence == sequence && metrics.available == available);
    if (!available) assert(metrics.low == 0 && metrics.total == 0);
    return metrics;
}

static void receive_mono_pdm(const int16_t *pattern, size_t pattern_count, size_t count)
{
    assert(!available_frames && count <= BURST_FRAMES);
    for (size_t i = 0; i < count; ++i) {
        dma_pdm[i] = pattern[i % pattern_count];
    }
    clock_us += count * UINT64_C(1000000) / 48000;
    next_frame = 0;
    available_frames = count;
}

static void run_pdm_step(void)
{
    const int16_t stabilization[] = { 23 };
    const int16_t signed_samples[] = { 0x1234, -2, INT16_MIN, INT16_MAX };
    const uint8_t expected[] = {
        0x00, 0x34, 0x12, 0x00, 0xfe, 0xff, 0x00, 0x00, 0x80, 0x00, 0xff, 0x7f,
    };
    switch (next_step++) {
    case 0:
        assert(toy_i2s_mic_record_begin(4) == ESP_OK);
        toy_i2s_mic_enable_airflow_metrics();
        receive_mono_pdm(stabilization, 1, DMA_FRAMES);
        break;
    case 1:
        assert(toy_i2s_mic_stats().samples == 0);
        receive_mono_pdm(signed_samples, 4, 2 * DMA_FRAMES);
        break;
    case 2: {
        uint8_t bytes[sizeof(expected)];
        assert(toy_i2s_mic_record_read(bytes, 4, 0) == 4);
        assert(memcmp(bytes, expected, sizeof(bytes)) == 0);
        assert(toy_i2s_mic_record_end() == ESP_OK);
        const toy_i2s_mic_stats_t stats = toy_i2s_mic_stats();
        assert(stats.samples == 2 * DMA_FRAMES && stats.nonzero == stats.samples && stats.peak == 32768);
        assert(expect_airflow_window(1, true).total > 0);
        longjmp(stopped, 1);
    }
    default:
        assert(false);
    }
}

static void receive_airflow_tone(size_t period, size_t frames)
{
    uint32_t tone[DMA_FRAMES];
    assert(period <= DMA_FRAMES);
    for (size_t i = 0; i < period; ++i) {
        // 16-bit-equivalent baseline 8192 with a square wave of amplitude 4096.
        tone[i] = i < period / 2 ? 0x300000 : 0x100000;
    }
    receive_frames(tone, period, frames, true);
}

static void run_clock_retry_step(TickType_t ticks)
{
    uint8_t bytes[sizeof(exact_pcm)];
    switch (next_step++) {
    case 0:
        fail_disables = 1;
        toy_i2s_mic_set_standby(true);
        toy_i2s_mic_set_standby(true);
        assert(!toy_i2s_mic_in_standby() && disable_attempts == 1);
        break;
    case 1:
        assert(disable_attempts == 1 && ticks == pdMS_TO_TICKS(30));
        clock_us += 239000;
        receive_frames(silence, 1, DMA_FRAMES, true);
        break;
    case 2:
        assert(disable_attempts == 1 && toy_i2s_mic_stats().samples == DMA_FRAMES);
        clock_us += 1000;
        break;
    case 3:
        assert(disable_attempts == 2 && toy_i2s_mic_in_standby() && ticks == portMAX_DELAY);
        fail_enables = 2;
        toy_i2s_mic_set_standby(false);
        assert(enable_attempts == 2 && toy_i2s_mic_in_standby());
        break;
    case 4:
        assert(enable_attempts == 2 && ticks == pdMS_TO_TICKS(250));
        clock_us += 249000;
        break;
    case 5:
        assert(enable_attempts == 2 && ticks == 1);
        clock_us += 10000;
        break;
    case 6:
        assert(enable_attempts == 3 && toy_i2s_mic_in_standby() && ticks == pdMS_TO_TICKS(250));
        clock_us += 250000;
        break;
    case 7:
        assert(enable_attempts == 4 && !toy_i2s_mic_in_standby());
        receive_frames(silence, 1, DMA_FRAMES, true);
        break;
    case 8:
        assert(toy_i2s_mic_stats().samples == DMA_FRAMES);  // Resume still drops the first DMA block.
        assert(toy_i2s_mic_record_begin(4) == ESP_OK);
        toy_i2s_mic_set_standby(true);
        assert(disable_attempts == 2 && !toy_i2s_mic_in_standby());
        receive_frames(full_left, 4, 4, true);
        break;
    case 9:
        assert(toy_i2s_mic_record_read(bytes, 4, 0) == 4 && memcmp(bytes, exact_pcm, sizeof(bytes)) == 0);
        fail_disables = 1;
        assert(toy_i2s_mic_record_end() == ESP_OK && disable_attempts == 3);
        assert(toy_i2s_mic_record_begin(4) == ESP_OK);
        clock_us += 250000;
        receive_frames(full_left, 4, 4, true);
        break;
    case 10:
        assert(disable_attempts == 3 && !toy_i2s_mic_in_standby());
        assert(toy_i2s_mic_record_read(bytes, 4, 0) == 4 && memcmp(bytes, exact_pcm, sizeof(bytes)) == 0);
        fail_disables = 1;
        assert(toy_i2s_mic_record_end() == ESP_OK && disable_attempts == 4);
        clock_us += 250000;
        break;
    case 11:
        assert(disable_attempts == 5 && toy_i2s_mic_in_standby() && ticks == portMAX_DELAY);
        longjmp(stopped, 1);
    default:
        assert(false);
    }
}

static void run_board_step(TickType_t ticks)
{
    if (clock_retry_test) {
        run_clock_retry_step(ticks);
        return;
    }
    static const uint32_t dc[] = { 0x200000 };
    uint8_t bytes[3 * BURST_FRAMES] = {0};
    switch (next_step++) {
    case 0:
        assert(toy_i2s_mic_record_begin(4) == ESP_OK);
        assert(toy_i2s_mic_record_begin(1) == ESP_ERR_INVALID_STATE);
        receive_frames(full_left, 4, 4, true);
        break;
    case 1: {
        assert(toy_i2s_mic_record_read(bytes, 4, 0) == 4);
        assert(memcmp(bytes, exact_pcm, sizeof(exact_pcm)) == 0);
        // All requested samples are already queued. A later overrun must only increment the total.
        overrun_dma();
        assert(toy_i2s_mic_record_end() == ESP_OK);
        const toy_i2s_mic_stats_t stats = toy_i2s_mic_stats();
        assert(stats.samples == 4 && stats.nonzero == 4 && stats.peak == 32768);
        assert(toy_i2s_mic_stats().peak == 0);
        expect_faults(1, 0, 0, TOY_I2S_MIC_FAULT_NONE);
        toy_i2s_mic_set_standby(true);
        toy_i2s_mic_set_standby(true);
        assert(toy_i2s_mic_in_standby() && disables == 1);
        standby_reads = reads;
        break;
    }
    case 2:
        assert(ticks == portMAX_DELAY && reads == standby_reads);
        fifo_reader_waiting = true;
        assert(toy_i2s_mic_record_begin(4) == ESP_ERR_INVALID_STATE && toy_i2s_mic_in_standby());
        fifo_reader_waiting = false;
        assert(toy_i2s_mic_record_begin(4) == ESP_OK && !toy_i2s_mic_in_standby());
        receive_frames(silence, 1, 200, true);
        break;
    case 3:
        assert(toy_i2s_mic_record_read(bytes, 4, 0) == 0);
        assert(toy_i2s_mic_stats().samples == 4);
        receive_frames(silence, 1, 279, true);
        break;
    case 4: {
        assert(toy_i2s_mic_record_read(bytes, 4, 0) == 0);
        const uint32_t wake_tail[] = { 0xffffff, 0x123456, 0xfedcba, 0x800000, 0x000001 };
        receive_frames(wake_tail, 5, 5, true);
        break;
    }
    case 5:
        assert(toy_i2s_mic_record_read(bytes, 4, 0) == 4);
        assert(memcmp(bytes, exact_pcm, sizeof(exact_pcm)) == 0);
        assert(toy_i2s_mic_stats().samples == 8);
        assert(toy_i2s_mic_record_end() == ESP_OK && toy_i2s_mic_in_standby());
        standby_reads = reads;
        break;
    case 6:
        assert(ticks == portMAX_DELAY && reads == standby_reads);
        toy_i2s_mic_set_standby(false);
        receive_frames(silence, 1, DMA_FRAMES, true);
        break;
    case 7:
        assert(toy_i2s_mic_stats().samples == 8);
        assert(toy_i2s_mic_record_begin(10) == ESP_OK);
        // A finite wait must recover a completed DMA block even if an early wake was lost.
        receive_frames(full_left, 4, 5, false);
        break;
    case 8:
        assert(toy_i2s_mic_record_read(bytes, 10, 0) == 5);
        assert(memcmp(bytes, exact_pcm, sizeof(exact_pcm)) == 0);
        assert(toy_i2s_mic_record_end() == ESP_ERR_INVALID_SIZE);
        expect_faults(1, 0, 0, TOY_I2S_MIC_FAULT_NONE);
        assert(toy_i2s_mic_record_begin(10) == ESP_OK);
        // An unfinished capture can end before the worker reads again.
        overrun_dma();
        assert(toy_i2s_mic_record_end() == ESP_ERR_INVALID_RESPONSE);
        expect_faults(2, 0, 0, TOY_I2S_MIC_FAULT_DMA_OVERRUN);
        assert(toy_i2s_mic_record_begin(10) == ESP_OK);
        expect_faults(2, 0, 0, TOY_I2S_MIC_FAULT_NONE);
        overrun_dma();
        receive_frames(full_left, 4, 5, true);
        break;
    case 9:
        assert(toy_i2s_mic_record_read(bytes, 10, 0) == 0);
        assert(toy_i2s_mic_record_begin(1) == ESP_ERR_INVALID_STATE);
        expect_faults(3, 0, 0, TOY_I2S_MIC_FAULT_DMA_OVERRUN);
        assert(toy_i2s_mic_record_end() == ESP_ERR_INVALID_RESPONSE);
        assert(toy_i2s_mic_record_begin(10) == ESP_OK);
        expect_faults(3, 0, 0, TOY_I2S_MIC_FAULT_NONE);
        fifo_full = true;
        receive_frames(full_left, 4, 5, true);
        break;
    case 10:
        assert(toy_i2s_mic_record_read(bytes, 10, 0) == 0);
        assert(toy_i2s_mic_record_end() == ESP_ERR_INVALID_RESPONSE);
        expect_faults(3, 1, 0, TOY_I2S_MIC_FAULT_FIFO_OVERRUN);
        fifo_full = false;
        assert(toy_i2s_mic_record_begin(10) == ESP_OK);
        fifo_short_send = true;
        receive_frames(full_left, 4, 5, true);
        break;
    case 11:
        assert(toy_i2s_mic_record_end() == ESP_ERR_INVALID_RESPONSE);
        expect_faults(3, 2, 0, TOY_I2S_MIC_FAULT_FIFO_OVERRUN);
        assert(toy_i2s_mic_record_begin(10) == ESP_OK);
        fail_read = true;
        receive_frames(full_left, 4, 5, true);
        break;
    case 12:
        assert(toy_i2s_mic_record_read(bytes, 10, 0) == 0);
        assert(toy_i2s_mic_record_end() == ESP_ERR_INVALID_RESPONSE);
        expect_faults(3, 2, 1, TOY_I2S_MIC_FAULT_READ_ERROR);
        assert(toy_i2s_mic_record_begin(10) == ESP_OK);
        misalign_read = true;
        receive_frames(full_left, 4, 5, true);
        break;
    case 13:
        assert(toy_i2s_mic_record_read(bytes, 10, 0) == 0);
        assert(toy_i2s_mic_record_end() == ESP_ERR_INVALID_RESPONSE);
        expect_faults(3, 2, 2, TOY_I2S_MIC_FAULT_READ_ERROR);
        fail_read = true;
        receive_frames(full_left, 4, 5, true);
        break;
    case 14:
        expect_faults(3, 2, 3, TOY_I2S_MIC_FAULT_READ_ERROR);
        assert(toy_i2s_mic_record_begin(BURST_FRAMES) == ESP_OK);
        expect_faults(3, 2, 3, TOY_I2S_MIC_FAULT_NONE);
        toy_i2s_mic_set_standby(true);
        assert(!toy_i2s_mic_in_standby());
        burst_reads = reads;
        receive_frames(full_left, 4, BURST_FRAMES, true);
        break;
    case 15:
        assert(reads >= burst_reads + 2 && !available_frames);
        assert(toy_i2s_mic_record_read(bytes, BURST_FRAMES, 0) == BURST_FRAMES);
        for (size_t i = 0; i < sizeof(bytes); i += sizeof(exact_pcm)) {
            assert(memcmp(bytes + i, exact_pcm, sizeof(exact_pcm)) == 0);
        }
        assert(toy_i2s_mic_record_end() == ESP_OK && toy_i2s_mic_in_standby());
        expect_faults(3, 2, 3, TOY_I2S_MIC_FAULT_NONE);
        standby_reads = reads;
        break;
    case 16:
        assert(ticks == portMAX_DELAY && reads == standby_reads);
        expect_airflow_window(0, false);
        toy_i2s_mic_enable_airflow_metrics();
        toy_i2s_mic_set_standby(false);
        receive_frames(dc, 1, 2 * DMA_FRAMES, true);
        break;
    case 17:
        // The first DMA block after wake is warm-up and never counts.
        expect_airflow_window(0, false);
        receive_frames(dc, 1, DMA_FRAMES, true);
        break;
    case 18: {
        const toy_i2s_mic_airflow_metrics_t metrics = expect_airflow_window(1, true);
        assert(metrics.low == 0 && metrics.total == 0);
        assert(metrics.sample_ms == (uint32_t)(clock_us / 1000));
        mic_epoch = metrics.epoch;
        receive_airflow_tone(480, 2 * DMA_FRAMES);
        break;
    }
    case 19: {
        const toy_i2s_mic_airflow_metrics_t metrics = expect_airflow_window(2, true);
        assert(metrics.total > 3500 && 4 * metrics.low > 3 * metrics.total);
        assert(metrics.epoch == mic_epoch);
        receive_airflow_tone(24, BURST_FRAMES);
        break;
    }
    case 20: {
        const toy_i2s_mic_airflow_metrics_t metrics = expect_airflow_window(4, true);
        assert(metrics.total > 3500 && 4 * metrics.low < metrics.total);
        toy_i2s_mic_enable_airflow_metrics();
        expect_airflow_window(4, true);
        toy_i2s_mic_set_standby(true);
        expect_airflow_window(4, false);
        break;
    }
    case 21:
        assert(ticks == portMAX_DELAY);
        toy_i2s_mic_set_standby(false);
        receive_frames(dc, 1, 2 * DMA_FRAMES, true);
        break;
    case 22:
        expect_airflow_window(4, false);
        receive_frames(dc, 1, DMA_FRAMES, true);
        break;
    case 23: {
        const toy_i2s_mic_airflow_metrics_t metrics = expect_airflow_window(5, true);
        assert(metrics.low == 0 && metrics.total == 0);
        assert(metrics.epoch != mic_epoch);
        mic_epoch = metrics.epoch;
        receive_frames(dc, 1, DMA_FRAMES, true);
        break;
    }
    case 24:
        overrun_dma();
        expect_airflow_window(5, false);
        receive_frames(dc, 1, DMA_FRAMES, true);
        break;
    case 25:
        receive_frames(dc, 1, DMA_FRAMES, true);
        break;
    case 26:
        expect_airflow_window(5, false);
        receive_frames(dc, 1, DMA_FRAMES, true);
        break;
    case 27:
        assert(expect_airflow_window(6, true).epoch != mic_epoch);
        fail_read = true;
        receive_frames(dc, 1, DMA_FRAMES, true);
        break;
    case 28:
        expect_airflow_window(6, false);
        assert(toy_i2s_mic_record_begin(4) == ESP_OK);
        receive_frames(full_left, 4, 4, true);
        break;
    case 29:
        assert(toy_i2s_mic_record_read(bytes, 4, 0) == 4);
        assert(memcmp(bytes, exact_pcm, sizeof(exact_pcm)) == 0);
        assert(toy_i2s_mic_record_end() == ESP_OK);
        mic_epoch = expect_airflow_window(6, false).epoch;
        toy_i2s_mic_set_standby(true);
        toy_i2s_mic_set_standby(false);
        clock_us = (UINT64_C(0xffffffff) - 25) * 1000;
        receive_frames(dc, 1, DMA_FRAMES, true);
        break;
    case 30:
        expect_airflow_window(6, false);
        receive_frames(dc, 1, 3 * DMA_FRAMES, true);
        break;
    case 31: {
        const toy_i2s_mic_airflow_metrics_t metrics = expect_airflow_window(7, true);
        // The window ends 10 ms before the final frame in this DMA read, across uptime wrap.
        assert(metrics.sample_ms == 4 && (uint32_t)(clock_us / 1000) == 14);
        assert(metrics.epoch != mic_epoch);
        mic_epoch = metrics.epoch;
        receive_frames(dc, 1, DMA_FRAMES, true);
        break;
    }
    case 32: {
        const toy_i2s_mic_airflow_metrics_t metrics = expect_airflow_window(8, true);
        assert(metrics.sample_ms == 24 && metrics.epoch == mic_epoch);
        longjmp(stopped, 1);
    }
    default:
        assert(false);
    }
}

int main(int argc, char *argv[])
{
    assert(argc < 3);
    clock_retry_test = argc == 2 && strcmp(argv[1], "clock-retry") == 0;
    pdm_test = argc == 2 && strcmp(argv[1], "pdm") == 0;
    if (argc == 2 && !clock_retry_test && !pdm_test) {
        if (strcmp(argv[1], "enable") == 0) init_failure = CLOCK_FAILURE;
        else if (strcmp(argv[1], "callback") == 0) init_failure = CALLBACK_FAILURE;
        else {
            assert(strcmp(argv[1], "task") == 0);
            init_failure = TASK_FAILURE;
        }
        assert(toy_i2s_mic_init(4, 6, 5, 48000) != ESP_OK);
        assert(!channel.running && !worker && channel_deletes == 1);
        assert(toy_i2s_mic_record_begin(1) == ESP_ERR_INVALID_STATE);
        // Exercise recovery without restarting the application process.
        init_failure = NO_FAILURE;
        assert(toy_i2s_mic_init(4, 6, 5, 48000) == ESP_OK);
        assert(channel.running && worker);
        return 0;
    }

    assert(toy_i2s_mic_record_begin(1) == ESP_ERR_INVALID_STATE);
    assert((pdm_test ? toy_i2s_mic_init_pdm(8, 9, 48000) : toy_i2s_mic_init(4, 6, 5, 48000)) == ESP_OK);
    assert(worker && channel.running);
    if (setjmp(stopped) == 0) {
        in_worker = true;
        worker->entry(worker->arg);
        assert(false);
    }
    if (pdm_test) {
        assert(next_step == 3);
        puts("PDM mono input, signed PCM16 in the PCM24 transport, and airflow metrics passed");
    } else if (clock_retry_test) {
        assert(next_step == 12);
        puts("I2S standby and resume retry after failures, with bounded wakeups and uninterrupted recording");
    } else {
        assert(next_step == 33);
        puts("I2S worker, signed 24-bit PCM, airflow metrics, standby and capture fault counters passed");
    }
    return 0;
}
