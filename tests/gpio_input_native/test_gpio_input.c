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
    assert(pin == 9 || pin == 13 || pin == 41);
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
    assert(toy_gpio_input_init(&button, -1, false, 35, TOY_GPIO_IDLE_AUTO) == ESP_ERR_INVALID_ARG);
    assert(toy_gpio_input_init(&button, 13, false, 35, TOY_GPIO_IDLE_AUTO) == ESP_OK);
    assert(last_config.pin_bit_mask == (UINT64_C(1) << 13) && last_config.mode == GPIO_MODE_INPUT);
    assert(last_config.pull_down_en == GPIO_PULLDOWN_ENABLE && last_config.pull_up_en == GPIO_PULLUP_DISABLE);
    for (uint32_t now = 20; now <= 120; now += 20) {
        set_level(&button, 0, now, false);
    }
    assert(button.ready && !button.idle && !button.raw && !toy_gpio_input_active(&button));
    set_level(&button, 1, 140, false);
    set_level(&button, 0, 160, false);
    set_level(&button, 1, 170, false);
    set_level(&button, 1, 204, false);
    assert(button.raw && !button.stable);
    set_level(&button, 1, 205, true);
    assert(toy_gpio_input_active(&button));
    set_level(&button, 1, 240, false);
    set_level(&button, 0, 260, false);
    set_level(&button, 0, 295, true);
    assert(!toy_gpio_input_active(&button));
}

static void test_sw4_active_low_double_tap(void)
{
    toy_gpio_input_t button = {0};
    assert(toy_gpio_input_init(&button, 41, true, 20, TOY_GPIO_ACTIVE_LOW) == ESP_OK);
    assert(last_config.pin_bit_mask == (UINT64_C(1) << 41));
    assert(last_config.pull_up_en == GPIO_PULLUP_ENABLE && last_config.pull_down_en == GPIO_PULLDOWN_DISABLE);
    for (unsigned now = 0; now < 100; now += 20) {
        set_level(&button, 0, now, false);  // Held during boot cannot confirm deletion.
        assert(!toy_gpio_input_active(&button));
    }
    for (unsigned start = 100; start <= 300; start += 200) {
        set_level(&button, 1, start, false);
        set_level(&button, 1, start + 20, false);
        assert(button.ready && !toy_gpio_input_active(&button));
        set_level(&button, 0, start + 40, false);
        set_level(&button, 1, start + 45, false);
        set_level(&button, 0, start + 50, false);
        set_level(&button, 0, start + 70, true);
        assert(toy_gpio_input_active(&button));
        set_level(&button, 1, start + 100, false);
        set_level(&button, 1, start + 120, true);
        assert(!toy_gpio_input_active(&button));
    }
}

static void test_airflow_with_inverted_polarity_and_clock_wrap(void)
{
    toy_gpio_input_t airflow = {0};
    assert(toy_gpio_input_init(&airflow, 9, true, 20, TOY_GPIO_IDLE_AUTO) == ESP_OK);
    assert(last_config.pin_bit_mask == (UINT64_C(1) << 9) && last_config.intr_type == GPIO_INTR_DISABLE);
    assert(last_config.pull_up_en == GPIO_PULLUP_ENABLE && last_config.pull_down_en == GPIO_PULLDOWN_DISABLE);
    const uint32_t startup = UINT32_MAX - 49;
    for (uint32_t age = 0; age < 100; age += 20) {
        set_level(&airflow, 1, startup + age, false);
        assert(!airflow.ready && !toy_gpio_input_active(&airflow));
    }
    set_level(&airflow, 1, startup + 99, false);
    assert(!airflow.ready);
    set_level(&airflow, 1, startup + 100, false);
    assert(airflow.ready && airflow.idle && airflow.raw && !toy_gpio_input_active(&airflow));
    set_level(&airflow, 0, startup + 120, false);
    set_level(&airflow, 0, startup + 139, false);
    assert(!toy_gpio_input_active(&airflow));
    set_level(&airflow, 0, startup + 140, true);
    assert(toy_gpio_input_active(&airflow));
    set_level(&airflow, 1, startup + 160, false);
    set_level(&airflow, 1, startup + 180, true);
    assert(!toy_gpio_input_active(&airflow));
}

static void test_startup_learns_inputs_independently(void)
{
    toy_gpio_input_t button, airflow;
    assert(toy_gpio_input_init(&button, 13, false, 35, TOY_GPIO_IDLE_AUTO) == ESP_OK);
    assert(toy_gpio_input_init(&airflow, 9, true, 20, TOY_GPIO_IDLE_AUTO) == ESP_OK);
    for (uint32_t now = 700; now <= 800; now += 20) {
        set_level(&button, now < 740, now, false);
        set_level(&airflow, 1, now, false);
        assert(!button.ready && !toy_gpio_input_active(&button));
        assert(!toy_gpio_input_active(&airflow));
    }
    assert(airflow.ready && !button.ready);
    set_level(&button, 0, 820, false);
    assert(!button.ready);
    set_level(&button, 0, 839, false);
    assert(!button.ready);
    set_level(&button, 0, 840, false);
    assert(button.ready && !button.idle && !toy_gpio_input_active(&button));
    set_level(&button, 1, 860, false);
    set_level(&button, 1, 895, true);
    assert(toy_gpio_input_active(&button));

    assert(toy_gpio_input_init(&airflow, 9, true, 20, TOY_GPIO_IDLE_AUTO) == ESP_OK);
    set_level(&airflow, 0, 1000, false);
    set_level(&airflow, 0, 1140, false);
    assert(!airflow.ready);
    for (uint32_t now = 1160; now <= 1260; now += 20) {
        set_level(&airflow, 1, now, false);
    }
    assert(airflow.ready && airflow.idle && !toy_gpio_input_active(&airflow));
}

static void test_fixed_polarity_ignores_held_boot_input(toy_gpio_input_polarity_t polarity)
{
    toy_gpio_input_t input;
    const bool active = polarity == TOY_GPIO_ACTIVE_HIGH;
    assert(toy_gpio_input_init(&input, 13, false, 35, polarity) == ESP_OK);
    for (uint32_t now = 700; now <= 1000; now += 20) {
        set_level(&input, active, now, false);
        assert(!input.ready && !toy_gpio_input_active(&input));
    }
    set_level(&input, !active, 1020, false);
    set_level(&input, active, 1040, false);
    set_level(&input, !active, 1060, false);
    set_level(&input, !active, 1094, false);
    assert(!input.ready && !toy_gpio_input_active(&input));
    set_level(&input, !active, 1095, false);
    assert(input.ready && !toy_gpio_input_active(&input));

    set_level(&input, active, 1110, false);
    set_level(&input, active, 1144, false);
    assert(!toy_gpio_input_active(&input));
    set_level(&input, active, 1145, true);
    assert(toy_gpio_input_active(&input));
    set_level(&input, !active, 1160, false);
    set_level(&input, !active, 1195, true);
    assert(!toy_gpio_input_active(&input));
}

static void test_runtime_gap_preserves_stable_level(int pin, bool active, uint16_t debounce_ms, uint32_t startup)
{
    toy_gpio_input_t input;
    const toy_gpio_input_polarity_t polarity = active ? TOY_GPIO_ACTIVE_HIGH : TOY_GPIO_ACTIVE_LOW;
    assert(toy_gpio_input_init(&input, pin, pin == 9, debounce_ms, polarity) == ESP_OK);
    set_level(&input, !active, startup, false);
    set_level(&input, !active, startup + debounce_ms, false);
    assert(input.ready && !toy_gpio_input_active(&input));

    const uint32_t first_press = startup + debounce_ms + 20;
    set_level(&input, active, first_press, false);
    const uint32_t last_candidate = first_press + debounce_ms - 1;
    set_level(&input, active, last_candidate, false);
    const uint32_t resumed_press = last_candidate + 51;
    set_level(&input, active, resumed_press, false);
    assert(input.ready && input.raw == active && !toy_gpio_input_active(&input));
    set_level(&input, active, resumed_press + debounce_ms - 1, false);
    set_level(&input, active, resumed_press + debounce_ms, true);
    assert(toy_gpio_input_active(&input));

    const uint32_t first_release = resumed_press + debounce_ms + 20;
    set_level(&input, !active, first_release, false);
    const uint32_t resumed_release = first_release + 51;
    set_level(&input, !active, resumed_release, false);
    assert(input.ready && input.raw != active && toy_gpio_input_active(&input));
    set_level(&input, !active, resumed_release + debounce_ms - 1, false);
    set_level(&input, !active, resumed_release + debounce_ms, true);
    assert(!toy_gpio_input_active(&input));

    const uint32_t boundary_press = resumed_release + debounce_ms + 20;
    set_level(&input, active, boundary_press, false);
    // A gap exactly at the limit preserves debounce progress.
    set_level(&input, active, boundary_press + 50, true);
    assert(toy_gpio_input_active(&input));
}

int main(void)
{
    test_nose_bounce_and_release();
    test_sw4_active_low_double_tap();
    test_airflow_with_inverted_polarity_and_clock_wrap();
    test_startup_learns_inputs_independently();
    test_fixed_polarity_ignores_held_boot_input(TOY_GPIO_ACTIVE_HIGH);
    test_fixed_polarity_ignores_held_boot_input(TOY_GPIO_ACTIVE_LOW);
    test_runtime_gap_preserves_stable_level(13, true, 35, 1000);
    test_runtime_gap_preserves_stable_level(9, false, 20, UINT32_MAX - 69);
    puts("GPIO inputs passed: startup confirmation, polarity, runtime sample gaps and timer wrap");
    return 0;
}
