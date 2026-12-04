#include "toy_vibration.h"

#include <stdint.h>

#include "driver/gpio.h"

esp_err_t toy_vibration_init(toy_vibration_t *motor, int gpio, bool active_high)
{
    if (!motor || gpio >= GPIO_PIN_COUNT || !GPIO_IS_VALID_OUTPUT_GPIO(gpio)) {
        return ESP_ERR_INVALID_ARG;
    }

    const gpio_config_t config = {
        .pin_bit_mask = UINT64_C(1) << gpio,
        .mode = GPIO_MODE_DISABLE,
        .pull_up_en = active_high ? GPIO_PULLUP_DISABLE : GPIO_PULLUP_ENABLE,
        .pull_down_en = active_high ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t result = gpio_config(&config);
    if (result != ESP_OK) {
        return result;
    }

    // Preload the inactive latch before the pad starts driving the external switch.
    result = gpio_set_level(gpio, !active_high);
    if (result != ESP_OK) {
        return result;
    }
    result = gpio_set_direction(gpio, GPIO_MODE_OUTPUT);
    if (result == ESP_OK) {
        *motor = (toy_vibration_t){ .gpio = gpio, .active_high = active_high, .initialized = true };
    }
    return result;
}

esp_err_t toy_vibration_set(const toy_vibration_t *motor, bool active)
{
    if (!motor) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!motor->initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    return gpio_set_level(motor->gpio, active == motor->active_high);
}
