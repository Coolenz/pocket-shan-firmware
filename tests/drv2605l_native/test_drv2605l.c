#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "toy_drv2605l.h"

static uint8_t regs[256];
static esp_timer_create_args_t timer_args;
static bool enabled, settled, registered, armed, timer_start_failure;
static unsigned operations, fail_operation;
static unsigned starts;

esp_err_t gpio_config(const gpio_config_t *config)
{
    assert(config->pin_bit_mask == (UINT64_C(1) << 38) && !enabled);
    assert(config->mode == GPIO_MODE_OUTPUT && config->pull_down_en && !config->pull_up_en);
    return ESP_OK;
}

esp_err_t gpio_set_level(int pin, unsigned level)
{
    assert(pin == 38 && level <= 1);
    enabled = level;
    settled = false;
    return ESP_OK;
}

void esp_rom_delay_us(unsigned delay)
{
    assert(enabled && delay >= 1500);
    settled = true;
}

esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus, const i2c_device_config_t *config,
                                    i2c_master_dev_handle_t *device)
{
    assert(bus == regs && !registered && config->dev_addr_length == I2C_ADDR_BIT_LEN_7);
    assert(config->device_address == 0x5a && config->scl_speed_hz == 100000);
    registered = true;
    *device = regs;
    return ESP_OK;
}

esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t device)
{
    assert(device == regs && registered && !enabled);
    registered = false;
    return ESP_OK;
}

esp_err_t i2c_master_transmit(i2c_master_dev_handle_t device, const uint8_t *data, size_t len, int timeout)
{
    assert(device == regs && registered && enabled && settled && len == 2 && timeout == 20);
    if (++operations == fail_operation) {
        return ESP_ERR_TIMEOUT;
    }
    assert(data[0] != 0x1e); // No OTP programming.
    regs[data[0]] = data[1];
    if (data[0] == 1 && data[1] == 5) {
        assert(armed && regs[2] == 0x7f && regs[0x17] == 138);
        assert(!(regs[0x1a] & 0x80) && (regs[0x1d] & 0x38) == 0x20);
        ++starts;
    }
    return ESP_OK;
}

esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t device, const uint8_t *data, size_t len,
                                     uint8_t *out, size_t size, int timeout)
{
    assert(device == regs && registered && enabled && settled && len == 1 && size == 1 && timeout == 20);
    if (++operations == fail_operation) {
        return ESP_ERR_TIMEOUT;
    }
    *out = regs[*data];
    return ESP_OK;
}

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *timer)
{
    timer_args = *args;
    *timer = &timer_args;
    return ESP_OK;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t delay)
{
    assert(timer == &timer_args && !armed && delay == 350000);
    if (timer_start_failure) {
        return ESP_ERR_INVALID_STATE;
    }
    armed = true;
    return ESP_OK;
}

esp_err_t esp_timer_stop(esp_timer_handle_t timer)
{
    assert(timer == &timer_args);
    if (!armed) {
        return ESP_ERR_INVALID_STATE;
    }
    armed = false;
    return ESP_OK;
}

static void reset(void)
{
    memset(regs, 0, sizeof(regs));
    regs[0] = 0xe0;
    regs[1] = 0x40;
    regs[2] = 0x7f;
    operations = fail_operation = starts = 0;
    registered = armed = timer_start_failure = false;
}

static void test_probe(void)
{
    reset();
    toy_drv2605l_t motor = {0};
    assert(toy_drv2605l_init(&motor, regs, 38, 0) == ESP_ERR_INVALID_ARG);
    assert(toy_drv2605l_init(&motor, regs, -1, 3000) == ESP_ERR_INVALID_ARG);
    regs[0] = 0x60;
    assert(toy_drv2605l_init(&motor, regs, 38, 3000) == ESP_ERR_INVALID_RESPONSE);
    assert(!enabled && !registered && !starts && !motor.device);
    regs[0] = 0xe2;
    assert(toy_drv2605l_init(&motor, regs, 38, 3000) == ESP_ERR_INVALID_STATE);
    assert(!enabled && !registered && !starts && !motor.device);
    regs[0] = 0xe0;
    assert(toy_drv2605l_init(&motor, regs, 38, 2500) == ESP_OK);
    assert(regs[0x17] == 115 && regs[1] == 0x40 && !enabled && !armed && !starts);
}

static void test_pulse_and_overcurrent(void)
{
    reset();
    toy_drv2605l_t motor = {0};
    assert(toy_drv2605l_init(&motor, regs, 38, 3000) == ESP_OK);
    assert(toy_drv2605l_set(&motor, true) == ESP_OK);
    assert(enabled && armed && starts == 1);
    const unsigned before = operations;
    for (unsigned i = 0; i < 20; ++i) {
        assert(toy_drv2605l_set(&motor, true) == ESP_OK);
    }
    assert(operations == before);
    assert(toy_drv2605l_set(&motor, false) == ESP_OK);
    assert(!enabled && !armed && regs[1] == 0x40);
    regs[0x17] = 0x8c;
    assert(toy_drv2605l_set(&motor, true) == ESP_OK && starts == 2);
    regs[0] = 0xe1;
    assert(toy_drv2605l_set(&motor, false) != ESP_OK);
    assert(!enabled && !armed && toy_drv2605l_set(&motor, true) != ESP_OK);
}

static void test_bus_errors(void)
{
    // Fail each transfer from probe through the stop status check.
    for (unsigned fault = 1; ; ++fault) {
        reset();
        toy_drv2605l_t motor = {0};
        fail_operation = fault;
        esp_err_t result = toy_drv2605l_init(&motor, regs, 38, 3000);
        if (result == ESP_OK) {
            result = toy_drv2605l_set(&motor, true);
            if (result == ESP_OK) {
                result = toy_drv2605l_set(&motor, false);
            }
        }
        assert(!enabled && !armed);
        if (fault > operations) {
            assert(result == ESP_OK && starts == 1);
            break;
        }
        assert(result == ESP_ERR_TIMEOUT && toy_drv2605l_set(&motor, true) != ESP_OK);
    }
}

static void test_cutoff(void)
{
    reset();
    toy_drv2605l_t motor = {0};
    assert(toy_drv2605l_init(&motor, regs, 38, 3000) == ESP_OK);
    assert(toy_drv2605l_set(&motor, true) == ESP_OK);
    armed = false;
    timer_args.callback(timer_args.arg);
    assert(!enabled);
    assert(toy_drv2605l_set(&motor, true) == ESP_ERR_TIMEOUT);
    assert(toy_drv2605l_set(&motor, false) == ESP_ERR_TIMEOUT);
    assert(starts == 1);

    reset();
    toy_drv2605l_t second = {0};
    assert(toy_drv2605l_init(&second, regs, 38, 3000) == ESP_OK);
    timer_start_failure = true;
    assert(toy_drv2605l_set(&second, true) != ESP_OK);
    assert(!enabled && !armed && !starts);
}

int main(void)
{
    test_probe();
    test_pulse_and_overcurrent();
    test_bus_errors();
    test_cutoff();
    puts("DRV2605L ERM probe, pulse, I2C failure, overcurrent and cutoff passed");
    return 0;
}
