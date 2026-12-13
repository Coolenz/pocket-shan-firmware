#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum { TOY_I2S_MIC_PCM_BYTES = 3 };

typedef enum {
    TOY_I2S_MIC_FAULT_NONE = 0,
    TOY_I2S_MIC_FAULT_DMA_OVERRUN = 1,
    TOY_I2S_MIC_FAULT_FIFO_OVERRUN = 2,
    TOY_I2S_MIC_FAULT_READ_ERROR = 3,
} toy_i2s_mic_fault_t;

typedef struct {
    uint32_t samples;
    uint32_t nonzero;
    uint16_t peak;
    uint32_t dma_overruns;
    uint32_t fifo_overruns;
    uint32_t read_errors;
    toy_i2s_mic_fault_t capture_fault;
} toy_i2s_mic_stats_t;

typedef struct {
    bool available;
    uint32_t sequence;
    uint32_t epoch;      // Changes when the DMA stream or the metric accumulator resets.
    uint32_t sample_ms;  // Estimated uptime at the end of this measurement window.
    // Mean absolute levels in 16-bit PCM units over the most recent complete window.
    uint16_t low;
    uint16_t total;
} toy_i2s_mic_airflow_metrics_t;

esp_err_t toy_i2s_mic_init(int sd, int ws, int sck, uint32_t sample_rate);
esp_err_t toy_i2s_mic_init_pdm(int data, int clk, uint32_t sample_rate);
void toy_i2s_mic_set_standby(bool standby);
bool toy_i2s_mic_in_standby(void);
toy_i2s_mic_stats_t toy_i2s_mic_stats(void);
// Enable after successful initialization. A complete window is required after each interruption.
void toy_i2s_mic_enable_airflow_metrics(void);
toy_i2s_mic_airflow_metrics_t toy_i2s_mic_airflow_metrics(void);
esp_err_t toy_i2s_mic_record_begin(size_t count);
size_t toy_i2s_mic_record_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms);
esp_err_t toy_i2s_mic_record_end(void);
