#include "toy_gpio_input.h"

#include "driver/gpio.h"

enum { AUTO_IDLE_STABLE_MS = 100, STARTUP_MAX_SAMPLE_GAP_MS = 50 };

esp_err_t toy_gpio_input_init(toy_gpio_input_t *input, int pin, bool pull_up, uint16_t debounce_ms,
                             toy_gpio_input_polarity_t polarity)
{
    if (!GPIO_IS_VALID_GPIO(pin) || (unsigned)polarity > TOY_GPIO_ACTIVE_LOW) {
        return ESP_ERR_INVALID_ARG;
    }
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = pull_up ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = pull_up ? GPIO_PULLDOWN_DISABLE : GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    *input = (toy_gpio_input_t){ .pin = pin, .debounce_ms = debounce_ms, .polarity = polarity,
                                .idle = polarity == TOY_GPIO_ACTIVE_LOW };
    return gpio_config(&config);
}

static void confirm_idle(toy_gpio_input_t *input, bool level, uint32_t now_ms)
{
    // A gap in observations cannot establish that the startup level stayed unchanged.
    if (!input->sampled || level != input->raw || now_ms - input->last_sample_at > STARTUP_MAX_SAMPLE_GAP_MS) {
        input->candidate_at = now_ms;
    }
    input->sampled = true;
    input->raw = level;
    input->last_sample_at = now_ms;
    const bool automatic = input->polarity == TOY_GPIO_IDLE_AUTO;
    const uint16_t settle_ms = automatic ? AUTO_IDLE_STABLE_MS : input->debounce_ms;
    if ((automatic || level == input->idle) && now_ms - input->candidate_at >= settle_ms) {
        input->idle = input->stable = level;
        input->ready = true;
    }
}

bool toy_gpio_input_sample(toy_gpio_input_t *input, uint32_t now_ms)
{
    const bool level = gpio_get_level(input->pin) != 0;
    if (!input->ready) {
        confirm_idle(input, level, now_ms);
        return false;
    }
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

bool toy_gpio_input_active(const toy_gpio_input_t *input)
{
    return input->ready && input->stable != input->idle;
}
