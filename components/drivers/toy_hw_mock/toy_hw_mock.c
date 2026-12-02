#include "toy_hw_mock.h"

#include "esp_log.h"

static toy_hw_input_t inputs;
static uint32_t blow_started;
static uint16_t blow_duration;

void toy_hw_mock_init(void)
{
    inputs = (toy_hw_input_t){ .battery = 82 };
    blow_duration = 0;
}

toy_hw_input_t toy_hw_mock_read(uint32_t now_ms)
{
    if (now_ms - blow_started >= blow_duration) {
        inputs.pressure_pa = 0;
    }
    const toy_hw_input_t sample = inputs;
    inputs.nose_pressed = false;
    return sample;
}

void toy_hw_mock_write(const toy_hw_output_t *output)
{
    ESP_LOGD("toy_hw_mock", "RGB %u/%u/%u brightness %u halo %u motor %u", output->red,
             output->green, output->blue, output->brightness, output->halo, (unsigned)output->motor);
}

void toy_hw_mock_press_nose(void)
{
    inputs.nose_pressed = true;
}

void toy_hw_mock_blow(uint32_t now_ms, int16_t pressure_pa, uint16_t duration_ms)
{
    inputs.pressure_pa = pressure_pa;
    blow_started = now_ms;
    blow_duration = duration_ms;
}

void toy_hw_mock_squeeze(uint8_t amount)
{
    inputs.squeeze = amount;
}
