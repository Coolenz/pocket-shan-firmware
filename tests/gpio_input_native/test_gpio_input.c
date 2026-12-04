#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "toy_gpio_input.h"

static int gpio_level[49];
static gpio_config_t last_config;

esp_err_t gpio_config(const gpio_config_t *config)
{
    last_config = *config;
    return ESP_OK;
}

int gpio_get_level(int pin)
{
    assert(pin == 9 || pin == 13);
    return gpio_level[pin];
}

static void set_level(toy_gpio_input_t *input, unsigned level, uint32_t now, bool changed)
{
    gpio_level[input->pin] = level;
    assert(toy_gpio_input_sample(input, now) == changed);
}

static void test_nose_bounce_and_release(void)
{
    toy_gpio_input_t button = {0};
    assert(toy_gpio_input_init(&button, -1, false, 35) == ESP_ERR_INVALID_ARG);
    assert(toy_gpio_input_init(&button, 13, false, 35) == ESP_OK);
    assert(last_config.pin_bit_mask == (UINT64_C(1) << 13) && last_config.mode == GPIO_MODE_INPUT);
    assert(last_config.pull_down_en == GPIO_PULLDOWN_ENABLE && last_config.pull_up_en == GPIO_PULLUP_DISABLE);
    gpio_level[13] = 0;
    toy_gpio_input_capture_idle(&button, 20);
    assert(!button.idle && !button.raw && !button.stable);
    set_level(&button, 1, 100, false);
    set_level(&button, 0, 120, false);
    set_level(&button, 1, 130, false);
    set_level(&button, 1, 164, false);
    assert(button.raw && !button.stable);
    set_level(&button, 1, 165, true);
    assert(button.stable != button.idle);
    set_level(&button, 1, 200, false);
    set_level(&button, 0, 220, false);
    set_level(&button, 0, 255, true);
    assert(button.stable == button.idle);
}

static void test_airflow_with_inverted_polarity_and_clock_wrap(void)
{
    toy_gpio_input_t airflow = {0};
    assert(toy_gpio_input_init(&airflow, 9, true, 20) == ESP_OK);
    assert(last_config.pin_bit_mask == (UINT64_C(1) << 9) && last_config.intr_type == GPIO_INTR_DISABLE);
    assert(last_config.pull_up_en == GPIO_PULLUP_ENABLE && last_config.pull_down_en == GPIO_PULLDOWN_DISABLE);
    gpio_level[9] = 1;
    toy_gpio_input_capture_idle(&airflow, UINT32_MAX - 55);
    assert(airflow.idle && airflow.raw && airflow.stable);
    set_level(&airflow, 0, UINT32_MAX - 10, false);
    set_level(&airflow, 0, 8, false);
    assert(airflow.stable == airflow.idle);
    set_level(&airflow, 0, 9, true);
    assert(airflow.stable != airflow.idle);
    set_level(&airflow, 1, 30, false);
    set_level(&airflow, 1, 50, true);
    assert(airflow.stable == airflow.idle);
}

int main(void)
{
    test_nose_bounce_and_release();
    test_airflow_with_inverted_polarity_and_clock_wrap();
    puts("GPIO inputs passed: default pulls and pins, debounce, opposite idle polarities and timer wrap");
    return 0;
}
