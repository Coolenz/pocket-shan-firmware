#include "bsp.h"
#include "bsp_audio.h"
#include "bsp_sim.h"
#include "nvs_flash.h"
#include "toy_hw_mock.h"

esp_err_t bsp_init(void)
{
    toy_hw_mock_init();
    return nvs_flash_init();
}

bsp_inputs_t bsp_read_inputs(uint32_t now_ms)
{
    const toy_hw_input_t input = toy_hw_mock_read(now_ms);
    return (bsp_inputs_t){ .nose_pressed = input.nose_pressed, .pressure_pa = input.pressure_pa,
                          .squeeze = input.squeeze, .battery = input.battery, .pressure_available = true };
}

bsp_diagnostics_t bsp_read_diagnostics(void)
{
    return (bsp_diagnostics_t){0};
}

esp_err_t bsp_mic_record_begin(size_t count)
{
    (void)count;
    return ESP_ERR_NOT_SUPPORTED;
}

size_t bsp_mic_record_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms)
{
    (void)pcm;
    (void)capacity;
    (void)timeout_ms;
    return 0;
}

esp_err_t bsp_mic_record_end(void) { return ESP_ERR_NOT_SUPPORTED; }

void bsp_write_outputs(const bsp_outputs_t *output)
{
    toy_hw_mock_write(&(toy_hw_output_t){
        output->red, output->green, output->blue, output->brightness, output->halo, output->motor,
    });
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
