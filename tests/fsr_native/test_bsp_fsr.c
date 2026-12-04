#include <assert.h>
#include <stdio.h>

#include "bsp_fsr.h"

enum { FSR_GPIO = 3, RELEASED = 1000, PRESSED = 3000, ADC_FAILURE = -1 };

static struct adc_oneshot_unit_ctx_t { unsigned reads; } adc;
static int next_raw;
static toy_fsr_t sensor;
static bsp_fsr_state_t state;
static bsp_peripherals_t status;

esp_err_t adc_oneshot_io_to_channel(int gpio, adc_unit_t *unit, adc_channel_t *channel)
{
    assert(gpio == FSR_GPIO);
    *unit = ADC_UNIT_1;
    *channel = ADC_CHANNEL_2;
    return ESP_OK;
}

esp_err_t adc_oneshot_config_channel(adc_oneshot_unit_handle_t handle, adc_channel_t channel,
                                     const adc_oneshot_chan_cfg_t *config)
{
    assert(handle == &adc && channel == ADC_CHANNEL_2);
    assert(config->bitwidth == ADC_BITWIDTH_12 && config->atten == ADC_ATTEN_DB_12);
    return ESP_OK;
}

esp_err_t adc_oneshot_read(adc_oneshot_unit_handle_t handle, adc_channel_t channel, int *raw)
{
    assert(handle == &adc && channel == ADC_CHANNEL_2);
    ++adc.reads;
    if (next_raw == ADC_FAILURE) {
        return ESP_ERR_TIMEOUT;
    }
    *raw = next_raw;
    return ESP_OK;
}

static void setup(void)
{
    sensor = (toy_fsr_t){0};
    state = (bsp_fsr_state_t){0};
    status = (bsp_peripherals_t){.fsr_ready = true, .battery_mv = 3780};
    adc.reads = 0;
    assert(toy_fsr_init(&sensor, &adc, FSR_GPIO, RELEASED, PRESSED) == ESP_OK);
}

static void check_sample(uint32_t now_ms, int sample, uint8_t expected)
{
    const bool valid = sample >= 0 && sample <= TOY_FSR_RAW_MAX;
    const uint16_t previous = status.fsr_raw;
    const unsigned reads = adc.reads;
    next_raw = sample;
    assert(bsp_fsr_sample(&state, &sensor, &status, now_ms) == expected);
    assert(status.fsr_sample_valid == valid && status.fsr_raw == (valid ? (uint16_t)sample : previous));
    assert(adc.reads == reads + 1 && status.battery_mv == 3780);
}

int main(void)
{
    status = (bsp_peripherals_t){0};
    assert(bsp_fsr_sample(&state, &sensor, &status, 0) == 0 && !status.fsr_sample_valid && !adc.reads);

    setup();
    check_sample(0, ADC_FAILURE, 0);
    check_sample(20, PRESSED, 0);
    check_sample(40, PRESSED, 100);
    check_sample(60, ADC_FAILURE, 100);
    check_sample(80, TOY_FSR_RAW_MAX + 1, 100);
    check_sample(100, PRESSED, 100);
    check_sample(120, RELEASED, 100);
    check_sample(140, RELEASED, 0);

    setup();
    check_sample(0, PRESSED, 0);
    check_sample(20, PRESSED, 100);
    check_sample(119, ADC_FAILURE, 100);
    check_sample(120, ADC_FAILURE, 0);
    check_sample(600, ADC_FAILURE, 0);
    check_sample(620, RELEASED, 0);
    check_sample(640, RELEASED, 0);
    check_sample(660, RELEASED, 0);
    check_sample(680, PRESSED, 0);
    check_sample(700, PRESSED, 100);

    setup();
    check_sample(0, PRESSED, 0);
    check_sample(20, PRESSED, 100);
    check_sample(140, PRESSED, 0);
    check_sample(160, PRESSED, 0);
    check_sample(180, ADC_FAILURE, 0);
    check_sample(200, PRESSED, 0);
    check_sample(220, PRESSED, 0);
    check_sample(240, PRESSED, 100);

    setup();
    check_sample(UINT32_MAX - 49, PRESSED, 0);
    check_sample(UINT32_MAX - 29, PRESSED, 100);
    check_sample(69, ADC_FAILURE, 100);
    check_sample(70, ADC_FAILURE, 0);
    check_sample(90, RELEASED, 0);

    puts("FSR transient hold, persistent failure, fresh median recovery and timer wrap passed");
    return 0;
}
