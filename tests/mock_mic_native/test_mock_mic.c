#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_timer.h"
#include "freertos/task.h"
#include "toy_mock_mic.h"

enum { SAMPLE_BYTES = 3, SAMPLE_RATE = 48000 };

static int owner_task;
static int other_task;
static TaskHandle_t current_task = &owner_task;
static int64_t now_us;
static uint32_t tick_us = 10000;
static unsigned delay_calls;
static unsigned lock_depth;

int64_t esp_timer_get_time(void)
{
    return now_us;
}

TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
    return current_task;
}

void vTaskDelay(TickType_t ticks)
{
    assert(ticks > 0);
    assert(lock_depth == 0);
    ++delay_calls;
    now_us += (int64_t)ticks * tick_us;
}

void portENTER_CRITICAL(portMUX_TYPE *lock)
{
    assert(!lock->locked);
    lock->locked = true;
    ++lock_depth;
}

void portEXIT_CRITICAL(portMUX_TYPE *lock)
{
    assert(lock->locked);
    assert(lock_depth > 0);
    lock->locked = false;
    --lock_depth;
}

static void expect_sample(const uint8_t *pcm, size_t index, uint8_t low, uint8_t middle,
                          uint8_t high)
{
    const uint8_t expected[] = {low, middle, high};
    assert(memcmp(pcm + index * SAMPLE_BYTES, expected, sizeof(expected)) == 0);
}

static void test_nonblocking_pcm(void)
{
    uint8_t pcm[52 * SAMPLE_BYTES];
    memset(pcm, 0xa5, sizeof(pcm));

    assert(toy_mock_mic_begin(50) == ESP_OK);
    assert(toy_mock_mic_read(pcm, 52, 0) == 0);
    now_us += 20;
    assert(toy_mock_mic_read(pcm, 52, 0) == 0);
    expect_sample(pcm, 0, 0xa5, 0xa5, 0xa5);

    ++now_us;
    assert(toy_mock_mic_read(pcm, 52, 0) == 1);
    expect_sample(pcm, 0, 0xfc, 0xff, 0xdf);
    expect_sample(pcm, 1, 0xa5, 0xa5, 0xa5);
    assert(toy_mock_mic_read(pcm + SAMPLE_BYTES, 51, 0) == 0);

    now_us += 1021;
    assert(toy_mock_mic_read(pcm + SAMPLE_BYTES, 26, 0) == 26);
    expect_sample(pcm, 27, 0xa5, 0xa5, 0xa5);
    assert(toy_mock_mic_read(pcm + 27 * SAMPLE_BYTES, 25, 0) == 23);
    assert(toy_mock_mic_read(pcm + 50 * SAMPLE_BYTES, 2, 0) == 0);
    assert(delay_calls == 0);

    expect_sample(pcm, 1, 0xa7, 0xaa, 0xe2);
    expect_sample(pcm, 11, 0x55, 0x55, 0xfd);
    expect_sample(pcm, 12, 0x00, 0x00, 0x00);
    expect_sample(pcm, 13, 0xab, 0xaa, 0x02);
    expect_sample(pcm, 23, 0x59, 0x55, 0x1d);
    expect_sample(pcm, 24, 0x04, 0x00, 0x20);
    expect_sample(pcm, 25, 0x59, 0x55, 0x1d);
    expect_sample(pcm, 36, 0x00, 0x00, 0x00);
    expect_sample(pcm, 47, 0xa7, 0xaa, 0xe2);
    assert(memcmp(pcm, pcm + 48 * SAMPLE_BYTES, 2 * SAMPLE_BYTES) == 0);
    expect_sample(pcm, 50, 0xa5, 0xa5, 0xa5);
    assert(toy_mock_mic_end() == ESP_OK);
}

static void test_timed_reads(void)
{
    uint8_t pcm[60 * SAMPLE_BYTES];

    assert(toy_mock_mic_begin(60) == ESP_OK);
    assert(toy_mock_mic_read(pcm, 60, 1) == 48);
    assert(delay_calls == 1);
    expect_sample(pcm, 47, 0xa7, 0xaa, 0xe2);
    assert(toy_mock_mic_read(pcm, 60, 5) == 12);
    assert(delay_calls == 1);
    expect_sample(pcm, 0, 0xfc, 0xff, 0xdf);
    assert(toy_mock_mic_read(pcm, 60, 5) == 0);
    assert(delay_calls == 1);
    assert(toy_mock_mic_end() == ESP_OK);
}

static void test_ownership_and_standby(void)
{
    uint8_t pcm[SAMPLE_BYTES];
    const unsigned previous_delay_calls = delay_calls;

    assert(!toy_mock_mic_in_standby());
    toy_mock_mic_set_standby(true);
    assert(toy_mock_mic_in_standby());

    assert(toy_mock_mic_begin(4) == ESP_OK);
    assert(!toy_mock_mic_in_standby());
    assert(toy_mock_mic_begin(1) == ESP_ERR_INVALID_STATE);

    current_task = &other_task;
    assert(toy_mock_mic_begin(1) == ESP_ERR_INVALID_STATE);
    assert(toy_mock_mic_init(SAMPLE_RATE, SAMPLE_BYTES) == ESP_ERR_INVALID_STATE);
    assert(toy_mock_mic_read(pcm, 1, 10) == 0);
    assert(delay_calls == previous_delay_calls);
    assert(toy_mock_mic_end() == ESP_ERR_INVALID_STATE);
    toy_mock_mic_set_standby(true);
    assert(!toy_mock_mic_in_standby());

    current_task = &owner_task;
    now_us += 21;
    assert(toy_mock_mic_read(pcm, 1, 0) == 1);
    expect_sample(pcm, 0, 0xfc, 0xff, 0xdf);
    assert(toy_mock_mic_end() == ESP_ERR_INVALID_SIZE);
    assert(toy_mock_mic_in_standby());

    current_task = &other_task;
    assert(toy_mock_mic_begin(1) == ESP_OK);
    assert(!toy_mock_mic_in_standby());
    toy_mock_mic_set_standby(false);
    assert(toy_mock_mic_read(pcm, 1, 0) == 0);
    now_us += 21;
    assert(toy_mock_mic_read(pcm, 1, 0) == 1);
    expect_sample(pcm, 0, 0xfc, 0xff, 0xdf);
    assert(toy_mock_mic_end() == ESP_OK);
    assert(!toy_mock_mic_in_standby());
}

int main(void)
{
    uint8_t pcm[SAMPLE_BYTES];

    assert(toy_mock_mic_begin(1) == ESP_ERR_INVALID_STATE);
    assert(toy_mock_mic_init(16000, SAMPLE_BYTES) == ESP_ERR_INVALID_ARG);
    assert(toy_mock_mic_init(SAMPLE_RATE, 2) == ESP_ERR_INVALID_ARG);
    assert(toy_mock_mic_init(SAMPLE_RATE, SAMPLE_BYTES) == ESP_OK);
    assert(toy_mock_mic_begin(0) == ESP_ERR_INVALID_ARG);
    assert(toy_mock_mic_read(pcm, 1, 1) == 0);
    assert(toy_mock_mic_end() == ESP_ERR_INVALID_STATE);

    test_nonblocking_pcm();
    test_timed_reads();
    test_ownership_and_standby();
    assert(lock_depth == 0);

    puts("Mock microphone PCM, pacing, deadlines, ownership and standby passed");
    return 0;
}
