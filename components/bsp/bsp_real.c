#include "bsp.h"
#include "bsp_audio.h"
#include "bsp_sim.h"

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "toy_gpio_input.h"
#include "toy_i2s_mic.h"

enum {
    MIC_SD = 4, MIC_SCK = 5, MIC_WS = 6,
    AIRFLOW_DO = 9, BUTTON_POWER = 12, BUTTON_OUT = 13,
};

static const char *TAG = "bsp";
static toy_gpio_input_t button, airflow;
static bool mic_ready;
static uint16_t button_presses, airflow_edges;

esp_err_t bsp_init(void)
{
    ESP_RETURN_ON_ERROR(nvs_flash_init(), TAG, "NVS init failed");
    ESP_RETURN_ON_ERROR(toy_gpio_input_init(&button, BUTTON_OUT, false, 35), TAG, "Button input init failed");
    ESP_RETURN_ON_ERROR(toy_gpio_input_init(&airflow, AIRFLOW_DO, true, 20), TAG, "Airflow input init failed");

    ESP_RETURN_ON_ERROR(gpio_set_level(BUTTON_POWER, 1), TAG, "Button power latch failed");
    ESP_RETURN_ON_ERROR(gpio_set_drive_capability(BUTTON_POWER, GPIO_DRIVE_CAP_0), TAG, "Button power drive failed");
    ESP_RETURN_ON_ERROR(gpio_set_direction(BUTTON_POWER, GPIO_MODE_OUTPUT), TAG, "Button power init failed");

    // Let the powered button and the airflow module settle before detecting idle polarity.
    vTaskDelay(pdMS_TO_TICKS(700));
    const uint32_t now = esp_timer_get_time() / 1000;
    toy_gpio_input_capture_idle(&button, now);
    toy_gpio_input_capture_idle(&airflow, now);

    const esp_err_t result = toy_i2s_mic_init(MIC_SD, MIC_WS, MIC_SCK, BSP_MIC_SAMPLE_RATE);
    mic_ready = result == ESP_OK;
    if (!mic_ready) {
        ESP_LOGW(TAG, "I2S microphone unavailable: %s", esp_err_to_name(result));
    }
    return ESP_OK;
}

bsp_inputs_t bsp_read_inputs(uint32_t now_ms)
{
    const bool pressed = toy_gpio_input_sample(&button, now_ms) && button.stable != button.idle;
    button_presses += pressed;
    airflow_edges += toy_gpio_input_sample(&airflow, now_ms);
    toy_i2s_mic_poll();
    return (bsp_inputs_t){ .nose_pressed = pressed, .battery = BSP_BATTERY_UNAVAILABLE,
                          .airflow_active = airflow.stable != airflow.idle };
}

bsp_diagnostics_t bsp_read_diagnostics(void)
{
    const toy_i2s_mic_stats_t mic = toy_i2s_mic_stats();
    return (bsp_diagnostics_t){
        .mic_ready = mic_ready, .button_ready = true, .airflow_ready = true,
        .airflow_raw = airflow.raw, .airflow_active = airflow.stable != airflow.idle,
        .button_raw = button.raw, .button_down = button.stable != button.idle,
        .mic_samples = mic.samples, .mic_nonzero = mic.nonzero, .mic_peak = mic.peak,
        .button_presses = button_presses, .airflow_edges = airflow_edges,
    };
}

void bsp_write_outputs(const bsp_outputs_t *output)
{
    // This wiring profile has no light, motor or other output modules.
    (void)output;
}

esp_err_t bsp_mic_record_begin(size_t count) { return toy_i2s_mic_record_begin(count); }
size_t bsp_mic_record_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms)
{
    return toy_i2s_mic_record_read(pcm, capacity, timeout_ms);
}
esp_err_t bsp_mic_record_end(void) { return toy_i2s_mic_record_end(); }

bool bsp_sim_available(void) { return false; }
void bsp_sim_press_nose(void) {}
void bsp_sim_blow(uint32_t now_ms, int16_t pressure_pa, uint16_t duration_ms)
{
    (void)now_ms;
    (void)pressure_pa;
    (void)duration_ms;
}
void bsp_sim_squeeze(uint8_t amount) { (void)amount; }
