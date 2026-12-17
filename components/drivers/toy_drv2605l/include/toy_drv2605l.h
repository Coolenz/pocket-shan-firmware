#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_timer.h"

typedef struct {
    i2c_master_dev_handle_t device;
    esp_timer_handle_t cutoff;
    int enable_gpio;
    uint8_t clamp;
    bool active;
    atomic_bool expired;
} toy_drv2605l_t;

// Hold EN low during board startup, including when no I2C bus or motor will be used.
// Call before init only. This does not update driver state or cancel its timer.
esp_err_t toy_drv2605l_hold_disabled(int enable_gpio);

// Use a zero-initialized board-lifetime instance and a synchronous BSP-owned bus.
// Only for eccentric rotating mass (ERM) motors. Specify the average drive in mV.
esp_err_t toy_drv2605l_init(toy_drv2605l_t *motor, i2c_master_bus_handle_t bus,
                           int enable_gpio, uint16_t drive_mv);

// Call from one task on every output frame. A repeated true never extends the cutoff.
// On error the driver holds EN low and rejects further starts until board restart.
esp_err_t toy_drv2605l_set(toy_drv2605l_t *motor, bool on);
