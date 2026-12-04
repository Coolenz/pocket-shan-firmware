#include "toy_mock_mic.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

enum {
    SAMPLE_RATE = 48000,
    PCM_BYTES = 3,
    TONE_PERIOD = 48,
    TONE_STEP = 174763,
    US_PER_SECOND = 1000000,
    US_PER_MS = 1000,
};

static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static bool initialized;
static bool standby_requested;
static TaskHandle_t capture_owner;
static uint64_t capture_start_us;
static size_t capture_count;
static size_t samples_read;

esp_err_t toy_mock_mic_init(uint32_t sample_rate, uint8_t sample_bytes)
{
    if (sample_rate != SAMPLE_RATE || sample_bytes != PCM_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&state_lock);
    if (capture_owner != NULL) {
        portEXIT_CRITICAL(&state_lock);
        return ESP_ERR_INVALID_STATE;
    }
    initialized = true;
    standby_requested = false;
    portEXIT_CRITICAL(&state_lock);
    return ESP_OK;
}

void toy_mock_mic_set_standby(bool standby)
{
    portENTER_CRITICAL(&state_lock);
    standby_requested = standby;
    portEXIT_CRITICAL(&state_lock);
}

bool toy_mock_mic_in_standby(void)
{
    portENTER_CRITICAL(&state_lock);
    const bool standby = initialized && standby_requested && capture_owner == NULL;
    portEXIT_CRITICAL(&state_lock);
    return standby;
}

esp_err_t toy_mock_mic_begin(size_t count)
{
    if (count == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    const TaskHandle_t caller = xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL(&state_lock);
    if (!initialized || capture_owner != NULL) {
        portEXIT_CRITICAL(&state_lock);
        return ESP_ERR_INVALID_STATE;
    }
    capture_owner = caller;
    capture_start_us = (uint64_t)esp_timer_get_time();
    capture_count = count;
    samples_read = 0;
    portEXIT_CRITICAL(&state_lock);
    return ESP_OK;
}

size_t toy_mock_mic_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms)
{
    if (pcm == NULL || capacity == 0) {
        return 0;
    }

    const TaskHandle_t caller = xTaskGetCurrentTaskHandle();
    uint64_t now_us = (uint64_t)esp_timer_get_time();
    const uint64_t deadline_us = now_us + (uint64_t)timeout_ms * US_PER_MS;
    size_t first_sample;
    size_t count;
    for (;;) {
        portENTER_CRITICAL(&state_lock);
        if (capture_owner != caller || samples_read == capture_count) {
            portEXIT_CRITICAL(&state_lock);
            return 0;
        }
        const uint64_t ready_us = now_us < deadline_us ? now_us : deadline_us;
        const uint64_t elapsed_us = ready_us - capture_start_us;
        const uint64_t samples_due = (elapsed_us / US_PER_SECOND) * SAMPLE_RATE +
                                     (elapsed_us % US_PER_SECOND) * SAMPLE_RATE / US_PER_SECOND;
        const size_t produced = samples_due < capture_count ? (size_t)samples_due : capture_count;
        const size_t available = produced - samples_read;
        if (available != 0) {
            first_sample = samples_read;
            count = capacity < available ? capacity : available;
            samples_read += count;
            portEXIT_CRITICAL(&state_lock);
            break;
        }
        portEXIT_CRITICAL(&state_lock);
        if (now_us >= deadline_us) {
            return 0;
        }

        // Recheck against elapsed time after yielding for a scheduler tick.
        vTaskDelay(1);
        now_us = (uint64_t)esp_timer_get_time();
    }

    for (size_t i = 0; i < count; ++i) {
        const int32_t phase = (int32_t)((first_sample + i) % TONE_PERIOD);
        const int32_t triangle = phase <= TONE_PERIOD / 2 ? phase : TONE_PERIOD - phase;
        const uint32_t sample = (uint32_t)((triangle - TONE_PERIOD / 4) * TONE_STEP);
        pcm[0] = (uint8_t)sample;
        pcm[1] = (uint8_t)(sample >> 8);
        pcm[2] = (uint8_t)(sample >> 16);
        pcm += PCM_BYTES;
    }
    return count;
}

esp_err_t toy_mock_mic_end(void)
{
    const TaskHandle_t caller = xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL(&state_lock);
    if (capture_owner != caller) {
        portEXIT_CRITICAL(&state_lock);
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t result = samples_read == capture_count ? ESP_OK : ESP_ERR_INVALID_SIZE;
    capture_owner = NULL;
    portEXIT_CRITICAL(&state_lock);
    return result;
}
