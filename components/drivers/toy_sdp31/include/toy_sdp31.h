#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

enum { TOY_SDP31_DEFAULT_ADDRESS = 0x21 };

typedef struct {
    i2c_master_dev_handle_t device;
    int64_t ready_at_us;
    bool measuring;
    bool synchronize_before_start;
} toy_sdp31_t;

/* Use a zero-initialized instance and a synchronous I2C bus. The caller owns the bus and serializes calls. */
esp_err_t toy_sdp31_init(toy_sdp31_t *sensor, i2c_master_bus_handle_t bus, uint8_t address);
/* Start averaged, temperature-compensated differential pressure measurements. */
esp_err_t toy_sdp31_start(toy_sdp31_t *sensor);
/* Stop measurements and return the sensor to idle. After failure the hardware state is unknown, so a later stop retries. */
esp_err_t toy_sdp31_stop(toy_sdp31_t *sensor);
/* Returns ESP_ERR_NOT_FINISHED during warm-up. Pa is rounded to the nearest integer and written only on success. */
esp_err_t toy_sdp31_read(toy_sdp31_t *sensor, int16_t *pressure_pa);
/* Remove the registered device after stopping measurements. The caller still owns the bus. */
esp_err_t toy_sdp31_deinit(toy_sdp31_t *sensor);
