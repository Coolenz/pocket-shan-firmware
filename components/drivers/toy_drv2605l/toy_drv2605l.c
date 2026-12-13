#include "toy_drv2605l.h"

#include "driver/gpio.h"
#include "esp_rom_sys.h"

// TI DRV2605L, SLOS854D §§8.4.1, 8.5.2.1 (eq. 6), 8.5.4.1 and 8.5.8.1.1.
enum {
    // Two ticks at the board's 100 Hz scheduler avoid a near-zero wait on a tick edge.
    ADDRESS = 0x5a, SPEED_HZ = 100000, TIMEOUT_MS = 20,
    ENABLE_SETTLE_US = 2000, CUTOFF_US = 350000,
    REG_STATUS = 0x00, REG_MODE = 0x01, REG_RTP = 0x02, REG_OD_CLAMP = 0x17,
    REG_FEEDBACK = 0x1a, REG_CONTROL3 = 0x1d,
    DEVICE_MASK = 0xe0, DEVICE_DRV2605L = 0xe0, OVER_TEMP = 2, OVER_CURRENT = 1,
    STANDBY = 0x40, RTP_MODE = 5, RTP_FULL = 0x7f,
    FEEDBACK_ERM = 0x36, ERM_OPEN_LOOP_SIGNED = 0xa0,
};

static esp_err_t write_reg(const toy_drv2605l_t *motor, uint8_t reg, uint8_t value)
{
    const uint8_t data[] = {reg, value};
    return i2c_master_transmit(motor->device, data, sizeof(data), TIMEOUT_MS);
}

static esp_err_t read_reg(const toy_drv2605l_t *motor, uint8_t reg, uint8_t *value)
{
    return i2c_master_transmit_receive(motor->device, &reg, 1, value, 1, TIMEOUT_MS);
}

static esp_err_t check_status(const toy_drv2605l_t *motor)
{
    uint8_t status;
    const esp_err_t err = read_reg(motor, REG_STATUS, &status);
    if (err != ESP_OK) {
        return err;
    }
    if ((status & DEVICE_MASK) != DEVICE_DRV2605L) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return (status & (OVER_TEMP | OVER_CURRENT)) ? ESP_ERR_INVALID_STATE : ESP_OK;
}

// Run in the ESP timer task even if the application task or its I2C transfer stalls.
static void cutoff(void *arg)
{
    toy_drv2605l_t *motor = arg;
    gpio_set_level(motor->enable_gpio, 0);
    atomic_store(&motor->expired, true);
}

static esp_err_t prepare(toy_drv2605l_t *motor)
{
    esp_err_t err = gpio_set_level(motor->enable_gpio, 1);
    if (err != ESP_OK) {
        return err;
    }
    esp_rom_delay_us(ENABLE_SETTLE_US);
    err = check_status(motor);
    // EN low preserves registers. Re-establish all drive settings after a possible brownout.
    const uint8_t settings[][2] = {
        {REG_MODE, STANDBY}, {REG_RTP, 0}, {REG_OD_CLAMP, motor->clamp},
        {REG_FEEDBACK, FEEDBACK_ERM}, {REG_CONTROL3, ERM_OPEN_LOOP_SIGNED},
    };
    for (size_t i = 0; err == ESP_OK && i < sizeof(settings) / sizeof(settings[0]); ++i) {
        err = write_reg(motor, settings[i][0], settings[i][1]);
    }
    uint8_t clamp;
    if (err == ESP_OK) {
        err = read_reg(motor, REG_OD_CLAMP, &clamp);
        if (err == ESP_OK && clamp != motor->clamp) {
            err = ESP_ERR_INVALID_RESPONSE;
        }
    }
    return err;
}

esp_err_t toy_drv2605l_init(toy_drv2605l_t *motor, i2c_master_bus_handle_t bus,
                           int enable_gpio, uint16_t drive_mv)
{
    if (!motor || !bus || enable_gpio < 0 || enable_gpio >= GPIO_PIN_COUNT ||
        !GPIO_IS_VALID_OUTPUT_GPIO(enable_gpio) || drive_mv < 22 || drive_mv > 5200) {
        return ESP_ERR_INVALID_ARG;
    }
    if (motor->device) {
        return ESP_ERR_INVALID_STATE;
    }
    motor->enable_gpio = enable_gpio;
    // Signed RTP 0x7f is full scale. Open-loop ERM uses OD_CLAMP, 21.59 mV per step.
    motor->clamp = (uint32_t)drive_mv * 100 / 2159;
    atomic_init(&motor->expired, false);
    // Preload low before routing the GPIO matrix to EN. Never enable an internal pull-up.
    const gpio_config_t enable = {
        .pin_bit_mask = UINT64_C(1) << enable_gpio,
        .mode = GPIO_MODE_OUTPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_set_level(enable_gpio, 0);
    if (err == ESP_OK) {
        err = gpio_config(&enable);
    }
    if (err != ESP_OK) {
        return err;
    }
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = ADDRESS,
        .scl_speed_hz = SPEED_HZ,
    };
    err = i2c_master_bus_add_device(bus, &config, &motor->device);
    if (err != ESP_OK) {
        return err;
    }
    err = prepare(motor);
    const esp_err_t disabled = gpio_set_level(enable_gpio, 0);
    if (err == ESP_OK) {
        err = disabled;
    }
    if (err == ESP_OK) {
        const esp_timer_create_args_t args = {.callback = cutoff, .arg = motor, .name = "erm_limit"};
        err = esp_timer_create(&args, &motor->cutoff);
    }
    if (err != ESP_OK) {
        i2c_master_bus_rm_device(motor->device);
        motor->device = NULL;
    }
    return err;
}

esp_err_t toy_drv2605l_set(toy_drv2605l_t *motor, bool on)
{
    if (!motor || !motor->device || !motor->cutoff) {
        return ESP_ERR_INVALID_STATE;
    }
    if (atomic_load(&motor->expired)) {
        motor->active = false;
        return ESP_ERR_TIMEOUT;
    }
    if (motor->active == on) {
        return ESP_OK;
    }
    esp_err_t err;
    if (on) {
        err = prepare(motor);
        if (err == ESP_OK) {
            err = esp_timer_start_once(motor->cutoff, CUTOFF_US);
        }
        if (err == ESP_OK) {
            err = write_reg(motor, REG_RTP, RTP_FULL);
        }
        if (err == ESP_OK) {
            err = write_reg(motor, REG_MODE, RTP_MODE);
        }
        if (err == ESP_OK && !atomic_load(&motor->expired)) {
            motor->active = true;
            return ESP_OK;
        }
    } else {
        err = write_reg(motor, REG_MODE, STANDBY);
        if (err == ESP_OK) {
            err = check_status(motor);
        }
    }
    // A NACK on stop must never leave RTP running. EN is independent of the bus.
    const esp_err_t disabled = gpio_set_level(motor->enable_gpio, 0);
    const esp_err_t stopped = esp_timer_stop(motor->cutoff);
    motor->active = false;
    if (err == ESP_OK) {
        err = disabled;
    }
    if (err == ESP_OK && (stopped != ESP_OK || atomic_load(&motor->expired))) {
        err = ESP_ERR_TIMEOUT;
    }
    if (err != ESP_OK) {
        atomic_store(&motor->expired, true);
    }
    return err;
}
