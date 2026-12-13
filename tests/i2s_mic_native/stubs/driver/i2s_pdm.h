#pragma once

#include "i2s_std.h"

typedef struct {
    struct { uint32_t sample_rate, downsampling; } clk_cfg;
    struct { unsigned data_width, mode, mask; } slot_cfg;
    struct { int clk, din; } gpio_cfg;
} i2s_pdm_rx_config_t;

#define I2S_DATA_BIT_WIDTH_16BIT 16
#define I2S_SLOT_MODE_MONO 1
#define I2S_PDM_SLOT_LEFT 2
#define I2S_PDM_DSR_8S 0
#define I2S_PDM_RX_CLK_DEFAULT_CONFIG(rate) {rate, I2S_PDM_DSR_8S}
#define I2S_PDM_RX_SLOT_PCM_FMT_DEFAULT_CONFIG(width, slot) {width, slot, I2S_PDM_SLOT_LEFT}

esp_err_t i2s_channel_init_pdm_rx_mode(i2s_chan_handle_t handle, const i2s_pdm_rx_config_t *config);
