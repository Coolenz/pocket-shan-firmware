#include "bsp_sdp31.h"

#include <stddef.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "toy_sdp31.h"

enum { POLL_MS = 20, SAMPLE_MAX_AGE_MS = 60, RETRY_MS = 1000, READ_FAILURE_LIMIT = 3 };

static const char *TAG = "bsp_sdp31";
static toy_sdp31_t sensor;
static TaskHandle_t worker_task;
static bool invert_pressure;
static portMUX_TYPE snapshot_lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    uint32_t epoch, sample_ms;
    int16_t pressure_pa;
    bool standby, valid;
} snapshot;

// After initialization, only the worker accesses this state and the sensor.
static struct {
    enum { STOPPED, RUNNING, NEEDS_STOP } phase;
    uint32_t epoch, retry_at;
    unsigned read_failures;
    bool fault, retrying;
} worker;

static uint32_t clock_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void publish_sample(uint32_t epoch, bool valid, int16_t pressure_pa)
{
    const uint32_t now = clock_ms();
    portENTER_CRITICAL(&snapshot_lock);
    if (snapshot.epoch == epoch && !snapshot.standby) {
        snapshot.valid = valid;
        snapshot.pressure_pa = pressure_pa;
        snapshot.sample_ms = now;
    }
    portEXIT_CRITICAL(&snapshot_lock);
}

static void back_off(esp_err_t error)
{
    worker.retry_at = clock_ms() + RETRY_MS;
    worker.retrying = true;
    if (!worker.fault) {
        ESP_LOGW(TAG, "Pressure input unavailable, using airflow GPIO: %s", esp_err_to_name(error));
        worker.fault = true;
    }
}

static void sample_pressure(uint32_t epoch, bool standby)
{
    if (worker.phase == NEEDS_STOP) {
        const esp_err_t result = toy_sdp31_stop(&sensor);
        worker.phase = STOPPED;
        if (result != ESP_OK) {
            back_off(result);
            if (standby) {
                worker.phase = NEEDS_STOP;
            }
        }
        return;
    }
    if (standby) {
        return;
    }
    if (worker.phase == STOPPED) {
        const esp_err_t result = toy_sdp31_start(&sensor);
        if (result != ESP_OK) {
            worker.phase = NEEDS_STOP;
            back_off(result);
        } else {
            worker.phase = RUNNING;
            worker.read_failures = 0;
        }
        return;
    }

    int16_t sample;
    const esp_err_t result = toy_sdp31_read(&sensor, &sample);
    if (result == ESP_ERR_NOT_FINISHED) {
        return;
    }
    if (result != ESP_OK) {
        publish_sample(epoch, false, 0);
        if (++worker.read_failures >= READ_FAILURE_LIMIT) {
            worker.phase = NEEDS_STOP;
            back_off(result);
        }
        return;
    }
    publish_sample(epoch, true, invert_pressure ? -sample : sample);
    worker.read_failures = 0;
    if (worker.fault) {
        ESP_LOGI(TAG, "Pressure input recovered");
        worker.fault = false;
    }
}

static TickType_t wait_ticks(uint32_t ms)
{
    const TickType_t ticks = pdMS_TO_TICKS(ms);
    return ticks ? ticks : 1;
}

static void pressure_task(void *arg)
{
    (void)arg;
    for (;;) {
        portENTER_CRITICAL(&snapshot_lock);
        const uint32_t epoch = snapshot.epoch;
        const bool standby = snapshot.standby;
        portEXIT_CRITICAL(&snapshot_lock);
        if (epoch != worker.epoch) {
            worker.epoch = epoch;
            worker.retrying = false;
            if (standby && worker.phase == RUNNING) {
                worker.phase = NEEDS_STOP;
            }
        }

        const uint32_t start = clock_ms();
        if (!worker.retrying || (int32_t)(start - worker.retry_at) >= 0) {
            worker.retrying = false;
            sample_pressure(epoch, standby);
        }

        TickType_t wait = portMAX_DELAY;
        if (worker.retrying) {
            const int32_t until_retry = (int32_t)(worker.retry_at - clock_ms());
            wait = wait_ticks(until_retry > 0 ? (uint32_t)until_retry : 1);
        } else if (!standby || worker.phase != STOPPED) {
            const uint32_t elapsed = clock_ms() - start;
            wait = wait_ticks(elapsed < POLL_MS ? POLL_MS - elapsed : 1);
        }
        ulTaskNotifyTake(pdTRUE, wait);
    }
}

esp_err_t bsp_sdp31_init(int sda, int scl, uint8_t address, bool invert)
{
    if (worker_task) {
        return ESP_ERR_INVALID_STATE;
    }
    if (sda < 0 || sda >= GPIO_PIN_COUNT || scl < 0 || scl >= GPIO_PIN_COUNT ||
        sda == scl || !GPIO_IS_VALID_OUTPUT_GPIO(sda) || !GPIO_IS_VALID_OUTPUT_GPIO(scl)) {
        return ESP_ERR_INVALID_ARG;
    }
    const i2c_master_bus_config_t config = {
        .i2c_port = -1, .sda_io_num = sda, .scl_io_num = scl,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
    };
    i2c_master_bus_handle_t bus;
    const esp_err_t bus_result = i2c_new_master_bus(&config, &bus);
    if (bus_result != ESP_OK) {
        return bus_result;
    }
    const esp_err_t result = toy_sdp31_init(&sensor, bus, address);
    if (result != ESP_OK) {
        i2c_del_master_bus(bus);
        return result;
    }
    invert_pressure = invert;
    TaskHandle_t task;
    if (xTaskCreate(pressure_task, "sdp31", 3072, NULL, 3, &task) != pdPASS) {
        toy_sdp31_deinit(&sensor);
        i2c_del_master_bus(bus);
        return ESP_ERR_NO_MEM;
    }
    worker_task = task;
    return ESP_OK;
}

void bsp_sdp31_set_standby(bool standby)
{
    if (!worker_task) {
        return;
    }
    portENTER_CRITICAL(&snapshot_lock);
    const bool changed = standby != snapshot.standby;
    if (changed) {
        snapshot.standby = standby;
        snapshot.valid = false;
        ++snapshot.epoch;
    }
    portEXIT_CRITICAL(&snapshot_lock);
    if (changed) {
        xTaskNotifyGive(worker_task);
    }
}

bool bsp_sdp31_read(int16_t *pressure_pa, uint32_t *sample_ms)
{
    if (!worker_task || !pressure_pa || !sample_ms) {
        return false;
    }
    portENTER_CRITICAL(&snapshot_lock);
    const bool valid = snapshot.valid;
    const int16_t pressure = snapshot.pressure_pa;
    const uint32_t sampled_at = snapshot.sample_ms;
    portEXIT_CRITICAL(&snapshot_lock);
    if (!valid || clock_ms() - sampled_at > SAMPLE_MAX_AGE_MS) {
        return false;
    }
    *pressure_pa = pressure;
    *sample_ms = sampled_at;
    return true;
}
