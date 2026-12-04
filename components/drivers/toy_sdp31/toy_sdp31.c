#include "toy_sdp31.h"

#include "esp_rom_sys.h"
#include "esp_timer.h"

/* Sensirion SDP3x-Digital, sections 4.3, 6.3.1–6.3.2 and 6.4–6.5. */
enum {
    ADDRESS_LAST = 0x23,
    I2C_SPEED_HZ = 400000,
    I2C_TIMEOUT_MS = 15,
    COMMAND_START = 0x3615,
    COMMAND_STOP = 0x3ff9,
    START_SETTLE_US = 20000,
    STOP_SETTLE_US = 500,
    MEASUREMENT_BYTES = 9,
};

static esp_err_t send_command(const toy_sdp31_t *sensor, uint16_t command)
{
    const uint8_t bytes[] = {(uint8_t)(command >> 8), (uint8_t)command};
    return i2c_master_transmit(sensor->device, bytes, sizeof(bytes), I2C_TIMEOUT_MS);
}

esp_err_t toy_sdp31_init(toy_sdp31_t *sensor, i2c_master_bus_handle_t bus, uint8_t address)
{
    if (!sensor || !bus || address < TOY_SDP31_DEFAULT_ADDRESS || address > ADDRESS_LAST) {
        return ESP_ERR_INVALID_ARG;
    }
    if (sensor->device) {
        return ESP_ERR_INVALID_STATE;
    }
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = address,
        .scl_speed_hz = I2C_SPEED_HZ,
    };
    i2c_master_dev_handle_t device;
    const esp_err_t result = i2c_master_bus_add_device(bus, &config, &device);
    if (result == ESP_OK) {
        *sensor = (toy_sdp31_t){.device = device, .synchronize_before_start = true};
    }
    return result;
}

esp_err_t toy_sdp31_start(toy_sdp31_t *sensor)
{
    if (!sensor || !sensor->device) {
        return ESP_ERR_INVALID_ARG;
    }
    if (sensor->measuring) {
        return ESP_OK;
    }
    if (sensor->synchronize_before_start) {
        // The sensor may still be measuring after an MCU restart. An idle sensor can NACK STOP.
        const esp_err_t stopped = send_command(sensor, COMMAND_STOP);
        if (stopped != ESP_OK && stopped != ESP_ERR_INVALID_STATE) {
            return stopped;
        }
        esp_rom_delay_us(STOP_SETTLE_US);
    }

    const esp_err_t result = send_command(sensor, COMMAND_START);
    sensor->measuring = result == ESP_OK;
    sensor->synchronize_before_start = !sensor->measuring;
    if (sensor->measuring) {
        sensor->ready_at_us = esp_timer_get_time() + START_SETTLE_US;
    }
    return result;
}

esp_err_t toy_sdp31_stop(toy_sdp31_t *sensor)
{
    if (!sensor || !sensor->device) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!sensor->measuring && !sensor->synchronize_before_start) {
        return ESP_OK;
    }

    const esp_err_t result = send_command(sensor, COMMAND_STOP);
    sensor->measuring = false;
    sensor->synchronize_before_start = result != ESP_OK;
    if (result == ESP_OK) {
        esp_rom_delay_us(STOP_SETTLE_US);
    }
    return result;
}

static uint16_t read_word(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] << 8 | bytes[1]);
}

static bool valid_word_crc(const uint8_t *bytes)
{
    uint8_t crc = 0xff;
    for (unsigned i = 0; i < 2; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (uint8_t)((crc << 1) ^ (crc & 0x80 ? 0x31 : 0));
        }
    }
    return crc == bytes[2];
}

esp_err_t toy_sdp31_read(toy_sdp31_t *sensor, int16_t *pressure_pa)
{
    if (!sensor || !sensor->device || !pressure_pa) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!sensor->measuring) {
        return ESP_ERR_INVALID_STATE;
    }
    if (esp_timer_get_time() < sensor->ready_at_us) {
        return ESP_ERR_NOT_FINISHED;
    }

    uint8_t bytes[MEASUREMENT_BYTES];
    const esp_err_t result = i2c_master_receive(sensor->device, bytes, sizeof(bytes), I2C_TIMEOUT_MS);
    if (result != ESP_OK) {
        return result;
    }
    for (unsigned i = 0; i < sizeof(bytes); i += 3) {
        if (!valid_word_crc(bytes + i)) {
            return ESP_ERR_INVALID_CRC;
        }
    }

    const int32_t scale = read_word(bytes + 6);
    if (scale == 0 || scale > INT16_MAX) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const int32_t raw = read_word(bytes);
    const int32_t signed_raw = raw <= INT16_MAX ? raw : raw - 65536;
    const int32_t rounded = signed_raw + (signed_raw < 0 ? -(scale / 2) : scale / 2);
    const int32_t pressure = rounded / scale;
    if (pressure == INT16_MIN) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *pressure_pa = (int16_t)pressure;
    return ESP_OK;
}

esp_err_t toy_sdp31_deinit(toy_sdp31_t *sensor)
{
    if (!sensor || !sensor->device) {
        return ESP_ERR_INVALID_ARG;
    }
    if (sensor->measuring) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t result = i2c_master_bus_rm_device(sensor->device);
    if (result == ESP_OK) {
        *sensor = (toy_sdp31_t){0};
    }
    return result;
}
