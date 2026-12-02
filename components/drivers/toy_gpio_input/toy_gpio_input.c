#include "toy_gpio_input.h"

#include "driver/gpio.h"

esp_err_t toy_gpio_input_init(toy_gpio_input_t *input, int pin, bool pull_up, uint16_t debounce_ms)
{
    if (!GPIO_IS_VALID_GPIO(pin)) {
        return ESP_ERR_INVALID_ARG;
    }
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = pull_up ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = pull_up ? GPIO_PULLDOWN_DISABLE : GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    *input = (toy_gpio_input_t){ .pin = pin, .debounce_ms = debounce_ms };
    return gpio_config(&config);
}

void toy_gpio_input_capture_idle(toy_gpio_input_t *input, uint32_t now_ms)
{
    const bool level = gpio_get_level(input->pin) != 0;
    input->idle = input->raw = input->stable = level;
    input->candidate_at = now_ms;
}

bool toy_gpio_input_sample(toy_gpio_input_t *input, uint32_t now_ms)
{
    const bool level = gpio_get_level(input->pin) != 0;
    if (level != input->raw) {
        input->raw = level;
        input->candidate_at = now_ms;
    }
    if (level != input->stable && now_ms - input->candidate_at >= input->debounce_ms) {
        input->stable = level;
        return true;
    }
    return false;
}
