#include <assert.h>
#include <setjmp.h>
#include <stdio.h>

#include "bsp_sdp31.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "toy_sdp31.h"

static TaskFunction_t task_main;
static int bus_handle, device_handle, thread_handle;
static jmp_buf paused_worker;
static TickType_t blocked_ticks;
static uint64_t time_ms;
static unsigned init_calls, deinit_calls, delete_bus_calls, start_calls, stop_calls, read_calls, notifications;
static esp_err_t read_result, stop_result;
static uint32_t read_time_ms;
static bool held, allow_create, in_worker, toggle_during_read;

int64_t esp_timer_get_time(void)
{
    return (int64_t)time_ms * 1000;
}

void portENTER_CRITICAL(portMUX_TYPE *mutex)
{
    assert(!held && !*mutex);
    held = *mutex = true;
}

void portEXIT_CRITICAL(portMUX_TYPE *mutex)
{
    assert(held && *mutex);
    held = *mutex = false;
}

int xTaskCreate(TaskFunction_t main, const char *name, unsigned stack_bytes, void *arg,
                unsigned priority, TaskHandle_t *task)
{
    assert(name && stack_bytes > 0 && priority > 0 && arg == NULL);
    if (!allow_create) {
        return 0;
    }
    task_main = main;
    *task = &thread_handle;
    return pdPASS;
}

void xTaskNotifyGive(TaskHandle_t task)
{
    assert(task == &thread_handle && !held);
    ++notifications;
}

uint32_t ulTaskNotifyTake(int clear, TickType_t ticks)
{
    assert(clear == pdTRUE && !held && in_worker);
    blocked_ticks = ticks;
    longjmp(paused_worker, 1);
}

static void run_worker_cycle(TickType_t expected_wait)
{
    assert(task_main && !in_worker);
    in_worker = true;
    if (setjmp(paused_worker) == 0) {
        task_main(NULL);
        assert(0 && "The worker must block once its current operation is complete");
    }
    in_worker = false;
    assert(blocked_ticks == expected_wait);
}

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *config, i2c_master_bus_handle_t *bus)
{
    assert(config->sda_io_num == 7 && config->scl_io_num == 8 && !in_worker && !held);
    *bus = &bus_handle;
    return ESP_OK;
}

esp_err_t i2c_del_master_bus(i2c_master_bus_handle_t bus)
{
    assert(bus == &bus_handle && !in_worker && deinit_calls > delete_bus_calls);
    ++delete_bus_calls;
    return ESP_OK;
}

esp_err_t toy_sdp31_init(toy_sdp31_t *sensor, i2c_master_bus_handle_t bus, uint8_t address)
{
    assert(bus == &bus_handle && address == TOY_SDP31_DEFAULT_ADDRESS && !in_worker && !held);
    sensor->device = &device_handle;
    ++init_calls;
    return ESP_OK;
}

esp_err_t toy_sdp31_deinit(toy_sdp31_t *sensor)
{
    assert(sensor->device == &device_handle && !in_worker && !held);
    sensor->device = NULL;
    ++deinit_calls;
    return ESP_OK;
}

esp_err_t toy_sdp31_start(toy_sdp31_t *sensor)
{
    assert(sensor->device == &device_handle && in_worker && !held);
    ++start_calls;
    return ESP_OK;
}

esp_err_t toy_sdp31_stop(toy_sdp31_t *sensor)
{
    assert(sensor->device == &device_handle && in_worker && !held);
    ++stop_calls;
    return stop_result;
}

esp_err_t toy_sdp31_read(toy_sdp31_t *sensor, int16_t *pressure_pa)
{
    assert(sensor->device == &device_handle && in_worker && !held);
    ++read_calls;
    time_ms += read_time_ms;
    if (toggle_during_read) {
        // Simulate a standby/wake pair while an I²C read is still in flight.
        bsp_sdp31_set_standby(true);
        bsp_sdp31_set_standby(false);
    }
    *pressure_pa = -42;
    return read_result;
}

void test_sdp31_log(const char *tag, const char *format, ...)
{
    assert(tag && format && !held);
}

const char *esp_err_to_name(esp_err_t error)
{
    return error == ESP_ERR_TIMEOUT ? "ESP_ERR_TIMEOUT" : "ESP_FAIL";
}

static void expect_unavailable(void)
{
    int16_t pressure = -1;
    uint32_t timestamp = 123;
    assert(!bsp_sdp31_read(&pressure, &timestamp));
    assert(pressure == -1 && timestamp == 123);
}

static void expect_sample(uint32_t completed_ms)
{
    int16_t pressure = 0;
    uint32_t timestamp = 0;
    assert(bsp_sdp31_read(&pressure, &timestamp));
    assert(pressure == 42 && timestamp == completed_ms);
}

int main(void)
{
    expect_unavailable();
    bsp_sdp31_set_standby(true);
    assert(bsp_sdp31_init(7, 8, TOY_SDP31_DEFAULT_ADDRESS, true) == ESP_ERR_NO_MEM);
    assert(init_calls == 1 && deinit_calls == 1 && delete_bus_calls == 1 && !notifications);
    expect_unavailable();

    allow_create = true;
    time_ms = 1000;
    assert(bsp_sdp31_init(7, 8, TOY_SDP31_DEFAULT_ADDRESS, true) == ESP_OK);
    assert(bsp_sdp31_init(7, 8, TOY_SDP31_DEFAULT_ADDRESS, true) == ESP_ERR_INVALID_STATE);
    run_worker_cycle(2);
    assert(start_calls == 1 && read_calls == 0);

    time_ms += 20;
    read_time_ms = 7;
    run_worker_cycle(1);
    expect_sample(1027);
    time_ms += 60;
    expect_sample(1027);
    ++time_ms;
    expect_unavailable();
    assert(read_calls == 1);

    read_time_ms = 0;
    run_worker_cycle(2);
    expect_sample(1088);
    read_result = ESP_ERR_NOT_FINISHED;
    run_worker_cycle(2);
    expect_sample(1088);
    read_result = ESP_ERR_TIMEOUT;
    run_worker_cycle(2);
    expect_unavailable();
    run_worker_cycle(2);

    time_ms = UINT32_MAX - 999u;
    run_worker_cycle(100);
    const unsigned reads_during_backoff = read_calls;
    time_ms += 990;
    run_worker_cycle(1);
    assert(!stop_calls && read_calls == reads_during_backoff);
    time_ms += 10;
    run_worker_cycle(2);
    assert(stop_calls == 1 && read_calls == reads_during_backoff);
    run_worker_cycle(2);
    assert(start_calls == 2);

    read_result = ESP_OK;
    toggle_during_read = true;
    run_worker_cycle(2);
    expect_unavailable();
    assert(notifications == 2);
    toggle_during_read = false;
    run_worker_cycle(2);
    expect_sample(0);

    bsp_sdp31_set_standby(true);
    expect_unavailable();
    stop_result = ESP_ERR_TIMEOUT;
    run_worker_cycle(100);
    assert(stop_calls == 2);
    stop_result = ESP_OK;
    time_ms += 1000;
    run_worker_cycle(portMAX_DELAY);
    assert(stop_calls == 3);
    const unsigned reads_in_standby = read_calls;
    bsp_sdp31_set_standby(true);
    run_worker_cycle(portMAX_DELAY);
    assert(read_calls == reads_in_standby && stop_calls == 3 && notifications == 3);
    bsp_sdp31_set_standby(false);
    run_worker_cycle(2);
    assert(start_calls == 3 && notifications == 4);

    time_ms = (UINT64_C(2) << 32) - 10;
    run_worker_cycle(2);
    time_ms += 20;
    expect_sample(UINT32_MAX - 9);
    time_ms += 41;
    expect_unavailable();
    puts("SDP31 worker passed: nonblocking snapshots, read failure, standby epochs, retry and clock wrap");
    return 0;
}
