#include "bsp.h"
#include "bsp_audio.h"
#include "bsp_sim.h"
#include "nvs_flash.h"
#include "toy_hw_mock.h"
#include "toy_mock_mic.h"

esp_err_t bsp_init(void)
{
    toy_hw_mock_init();
    esp_err_t err = toy_mock_mic_init(BSP_MIC_SAMPLE_RATE, BSP_MIC_SAMPLE_BYTES);
    if (err != ESP_OK) {
        return err;
    }
    return nvs_flash_init();
}

void bsp_set_standby(bool standby) { toy_mock_mic_set_standby(standby); }
bool bsp_mic_in_standby(void) { return toy_mock_mic_in_standby(); }
esp_err_t bsp_sleep_until_nose(void) { return ESP_ERR_NOT_SUPPORTED; }

bsp_inputs_t bsp_read_inputs(uint32_t now_ms)
{
    const toy_hw_input_t input = toy_hw_mock_read(now_ms);
    return (bsp_inputs_t){ .nose_pressed = input.nose_pressed, .pressure_pa = input.pressure_pa, .pressure_sample_ms = now_ms,
                          .squeeze = input.squeeze, .battery = input.battery, .pressure_available = true };
}

bsp_diagnostics_t bsp_read_diagnostics(void)
{
    return (bsp_diagnostics_t){0};
}

bsp_peripherals_t bsp_read_peripherals(void)
{
    return (bsp_peripherals_t){0};
}

esp_err_t bsp_mic_record_begin(size_t count)
{
    return toy_mock_mic_begin(count);
}

size_t bsp_mic_record_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms)
{
    return toy_mock_mic_read(pcm, capacity, timeout_ms);
}

esp_err_t bsp_mic_record_end(void) { return toy_mock_mic_end(); }

void bsp_write_outputs(const bsp_outputs_t *output)
{
    toy_hw_mock_write(&(toy_hw_output_t){
        output->red, output->green, output->blue, output->brightness, output->halo, output->motor,
    });
}

uint8_t bsp_led_count(void) { return 0; }

bsp_led_layout_t bsp_led_default_layout(void) { return BSP_LIGHT_UNIFORM; }

uint8_t bsp_led_default_origin(void) { return 0; }

void bsp_led_set_layout(bsp_led_layout_t layout, uint8_t origin)
{
    (void)layout;
    (void)origin;
}

bool bsp_sim_available(void)
{
    return true;
}

void bsp_sim_press_nose(void)
{
    toy_hw_mock_press_nose();
}

void bsp_sim_blow(uint32_t now_ms, int16_t pressure_pa, uint16_t duration_ms)
{
    toy_hw_mock_blow(now_ms, pressure_pa, duration_ms);
}

void bsp_sim_squeeze(uint8_t amount)
{
    toy_hw_mock_squeeze(amount);
}
