#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "toy_drv2605l.h"

static uint8_t regs[256];
static esp_timer_create_args_t timer_args;
static bool enabled, settled, registered, armed, timer_start_failure;
static bool timer_created, timer_create_failure, expire_on_start, expire_on_settle;
static bool callback_pending_on_stop;
static esp_err_t level_error, config_error;
static unsigned gpio_configs;
static unsigned operations, fail_operation, expire_operation;
static unsigned starts, enables;
static int corrupt_read;

static void expire(void)
{
    assert(armed);
    armed = false;
    timer_args.callback(timer_args.arg);
    assert(!enabled);
}

esp_err_t gpio_config(const gpio_config_t *config)
{
    assert(config->pin_bit_mask == (UINT64_C(1) << 38) && !enabled);
    assert(config->mode == GPIO_MODE_OUTPUT && config->pull_down_en && !config->pull_up_en);
    assert(config->intr_type == GPIO_INTR_DISABLE);
    ++gpio_configs;
    return config_error;
}

esp_err_t gpio_set_level(int pin, unsigned level)
{
    assert(pin == 38 && level <= 1);
    if (level_error != ESP_OK) {
        return level_error;
    }
    if (level) {
        // EN may resume the chip's retained RTP mode, even during first probe.
        assert(armed);
        ++enables;
    }
    enabled = level;
    settled = false;
    return ESP_OK;
}

void esp_rom_delay_us(unsigned delay)
{
    assert(enabled && delay >= 1500);
    settled = true;
    if (expire_on_settle) {
        expire();
    }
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
    if (operations == expire_operation) {
        // The operation already reached the device when the timer fired.
        expire();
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
    if (*data == corrupt_read) {
        *out ^= 0xff;
    }
    if (operations == expire_operation) {
        expire();
    }
    return ESP_OK;
}

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *timer)
{
    assert(!timer_created && !enabled);
    if (timer_create_failure) {
        return ESP_ERR_INVALID_STATE;
    }
    timer_created = true;
    timer_args = *args;
    *timer = &timer_args;
    return ESP_OK;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t delay)
{
    assert(timer_created && timer == &timer_args && !enabled && !armed && delay == 350000);
    if (timer_start_failure) {
        return ESP_ERR_INVALID_STATE;
    }
    armed = true;
    if (expire_on_start) {
        expire();
    }
    return ESP_OK;
}

esp_err_t esp_timer_stop(esp_timer_handle_t timer)
{
    assert(timer_created && timer == &timer_args && !enabled);
    if (!armed) {
        return ESP_ERR_INVALID_STATE;
    }
    armed = false;
    // A dispatched one-shot has already left the queue when the callback runs.
    return callback_pending_on_stop ? ESP_ERR_INVALID_STATE : ESP_OK;
}

esp_err_t esp_timer_delete(esp_timer_handle_t timer)
{
    assert(timer == &timer_args && timer_created && !armed && !enabled);
    timer_created = false;
    return ESP_OK;
}

static void reset(void)
{
    memset(regs, 0, sizeof(regs));
    regs[0] = 0xe0;
    regs[1] = 0x40;
    regs[2] = 0x7f;
    level_error = config_error = ESP_OK;
    gpio_configs = 0;
    enabled = settled = false;
    operations = fail_operation = expire_operation = starts = enables = 0;
    registered = armed = timer_start_failure = timer_create_failure = timer_created = false;
    expire_on_start = expire_on_settle = callback_pending_on_stop = false;
    corrupt_read = -1;
}

static void test_hold_disabled(void)
{
    reset();
    // A stale high latch must be cleared before switching the pad to output.
    enabled = true;
    assert(toy_drv2605l_hold_disabled(-1) == ESP_ERR_INVALID_ARG);
    assert(toy_drv2605l_hold_disabled(GPIO_PIN_COUNT) == ESP_ERR_INVALID_ARG);
    assert(enabled && !gpio_configs);
    assert(toy_drv2605l_hold_disabled(38) == ESP_OK);
    assert(!enabled && gpio_configs == 1 && !enables);
    assert(!registered && !timer_created && !operations);

    toy_drv2605l_t motor = {0};
    assert(toy_drv2605l_init(&motor, NULL, 38, 3000) == ESP_ERR_INVALID_ARG);
    assert(gpio_configs == 1);
    assert(toy_drv2605l_init(&motor, regs, 38, 3000) == ESP_OK);
    assert(gpio_configs == 2 && !enabled);

    reset();
    enabled = true;
    level_error = ESP_ERR_TIMEOUT;
    assert(toy_drv2605l_hold_disabled(38) == ESP_ERR_TIMEOUT);
    assert(enabled && !gpio_configs);
    level_error = ESP_OK;
    config_error = ESP_ERR_INVALID_STATE;
    assert(toy_drv2605l_hold_disabled(38) == ESP_ERR_INVALID_STATE);
    assert(!enabled && gpio_configs == 1);
    toy_drv2605l_t failed = {0};
    assert(toy_drv2605l_init(&failed, regs, 38, 3000) == ESP_ERR_INVALID_STATE);
    assert(gpio_configs == 2 && !registered && !timer_created && !operations && !enables);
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
    expire();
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

static void test_guarded_probe(void)
{
    // Main MCU rebooted with U5 still powered and its RTP registers retained.
    for (unsigned fault = 0; fault < 5; ++fault) {
        reset();
        regs[1] = 5;
        toy_drv2605l_t motor = {0};
        timer_create_failure = fault == 0;
        timer_start_failure = fault == 1;
        expire_on_start = fault == 2;
        expire_on_settle = fault == 3;
        const esp_err_t err = toy_drv2605l_init(&motor, regs, 38, 3000);
        assert(!enabled && !armed && !starts);
        if (fault < 4) {
            assert(err != ESP_OK && !registered && !timer_created);
            assert(!motor.cutoff && !motor.device && operations == 0);
            assert(enables == (fault == 3 ? 1u : 0u));
        } else {
            assert(err == ESP_OK && regs[1] == 0x40 && regs[2] == 0);
        }
    }
}

static void test_expiry_during_io(void)
{
    // Exhaust all transfer boundaries, including the final standby/status pair.
    for (unsigned fault = 1; ; ++fault) {
        reset();
        toy_drv2605l_t motor = {0};
        expire_operation = fault;
        esp_err_t result = toy_drv2605l_init(&motor, regs, 38, 3000);
        if (result == ESP_OK) {
            result = toy_drv2605l_set(&motor, true);
            if (result == ESP_OK) {
                result = toy_drv2605l_set(&motor, false);
            }
        } else {
            assert(!registered && !timer_created);
        }
        assert(!enabled && !armed);
        if (fault > operations) {
            assert(result == ESP_OK && starts == 1);
            break;
        }
        assert(result == ESP_ERR_TIMEOUT && operations == fault);
        const unsigned before = enables;
        assert(toy_drv2605l_set(&motor, true) != ESP_OK && enables == before);
    }
}

static void test_fault_before_playback(void)
{
    const int profile[] = {1, 2, 0x17, 0x1a, 0x1d};
    for (size_t i = 0; i < sizeof(profile) / sizeof(profile[0]); ++i) {
        reset();
        toy_drv2605l_t motor = {0};
        assert(toy_drv2605l_init(&motor, regs, 38, 3000) == ESP_OK);
        corrupt_read = profile[i];
        assert(toy_drv2605l_set(&motor, true) == ESP_ERR_INVALID_RESPONSE);
        assert(!enabled && !starts && !armed && !motor.active && !regs[2]);
        corrupt_read = -1;
        assert(toy_drv2605l_set(&motor, true) != ESP_OK && !enabled);
    }
}

static void test_expiry_races(void)
{
    for (unsigned fault = 0; fault < 3; ++fault) {
        reset();
        toy_drv2605l_t motor = {0};
        assert(toy_drv2605l_init(&motor, regs, 38, 3000) == ESP_OK);
        expire_on_start = fault == 0;
        expire_on_settle = fault == 1;
        callback_pending_on_stop = fault == 2;
        if (callback_pending_on_stop) {
            assert(toy_drv2605l_set(&motor, true) == ESP_OK);
            assert(toy_drv2605l_set(&motor, false) == ESP_ERR_TIMEOUT);
            // No new pulse while the timer task is about to cut off the old one.
            assert(toy_drv2605l_set(&motor, true) == ESP_ERR_TIMEOUT);
            timer_args.callback(timer_args.arg);
        } else {
            assert(toy_drv2605l_set(&motor, true) == ESP_ERR_TIMEOUT && !starts);
            assert(enables == (expire_on_start ? 1u : 2u));
        }
        assert(!enabled && !armed && !motor.active);
        const unsigned before = enables;
        assert(toy_drv2605l_set(&motor, true) != ESP_OK && enables == before);
    }
}

int main(void)
{
    test_hold_disabled();
    test_probe();
    test_pulse_and_overcurrent();
    test_bus_errors();
    test_cutoff();
    test_guarded_probe();
    test_expiry_during_io();
    test_fault_before_playback();
    test_expiry_races();
    puts("DRV2605L guarded probe, ERM profile, pulse, I2C faults and cutoff races passed");
    return 0;
}
