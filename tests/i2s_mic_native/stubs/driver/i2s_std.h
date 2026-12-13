#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct mic_test_channel *i2s_chan_handle_t;
typedef struct { size_t size; } i2s_event_data_t;
typedef struct { int port; unsigned dma_frame_num; } i2s_chan_config_t;
typedef struct {
    struct { uint32_t sample_rate; } clk_cfg;
    struct { unsigned data_width, mode; bool philips; } slot_cfg;
    struct { int mclk, bclk, ws, dout, din; } gpio_cfg;
} i2s_std_config_t;
typedef struct {
    bool (*on_recv)(i2s_chan_handle_t, i2s_event_data_t *, void *);
    bool (*on_recv_q_ovf)(i2s_chan_handle_t, i2s_event_data_t *, void *);
} i2s_event_callbacks_t;

#define I2S_NUM_AUTO (-1)
#define I2S_NUM_0 0
#define I2S_ROLE_MASTER 0
#define I2S_GPIO_UNUSED (-1)
#define I2S_DATA_BIT_WIDTH_32BIT 32
#define I2S_SLOT_MODE_STEREO 2
#define I2S_CHANNEL_DEFAULT_CONFIG(number, mode) ((i2s_chan_config_t){.port = (number)})
#define I2S_STD_CLK_DEFAULT_CONFIG(rate) {rate}
#define I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(width, slot) {width, slot, true}

esp_err_t i2s_new_channel(const i2s_chan_config_t *config, i2s_chan_handle_t *tx, i2s_chan_handle_t *rx);
esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t handle, const i2s_std_config_t *config);
esp_err_t i2s_channel_register_event_callback(i2s_chan_handle_t handle,
                                             const i2s_event_callbacks_t *callbacks, void *arg);
esp_err_t i2s_channel_enable(i2s_chan_handle_t handle);
esp_err_t i2s_channel_disable(i2s_chan_handle_t handle);
esp_err_t i2s_del_channel(i2s_chan_handle_t handle);
esp_err_t i2s_channel_read(i2s_chan_handle_t handle, void *output, size_t size, size_t *read, unsigned timeout_ms);
