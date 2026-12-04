#include "toy_fsr.h"

enum { RELEASE_DEADBAND_PERCENT = 2 };

esp_err_t toy_fsr_init(toy_fsr_t *fsr, adc_oneshot_unit_handle_t adc1, int gpio,
                       unsigned released_raw, unsigned pressed_raw)
{
    if (!fsr || !adc1 || released_raw > TOY_FSR_RAW_MAX || pressed_raw > TOY_FSR_RAW_MAX || released_raw == pressed_raw) {
        return ESP_ERR_INVALID_ARG;
    }
    if (fsr->adc) {
        return ESP_ERR_INVALID_STATE;
    }

    adc_unit_t unit;
    adc_channel_t channel;
    esp_err_t result = adc_oneshot_io_to_channel(gpio, &unit, &channel);
    if (result != ESP_OK) {
        return result;
    }
    if (unit != ADC_UNIT_1) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    const adc_oneshot_chan_cfg_t channel_config = { .bitwidth = ADC_BITWIDTH_12, .atten = ADC_ATTEN_DB_12 };
    result = adc_oneshot_config_channel(adc1, channel, &channel_config);
    if (result != ESP_OK) {
        return result;
    }

    *fsr = (toy_fsr_t){
        .adc = adc1, .channel = channel,
        .released_raw = (uint16_t)released_raw, .pressed_raw = (uint16_t)pressed_raw,
        .previous_raw = (uint16_t)released_raw, .older_raw = (uint16_t)released_raw,
    };
    return ESP_OK;
}

static int median(int first, int second, int latest)
{
    if (first > second) {
        const int swap = first;
        first = second;
        second = swap;
    }
    if (latest < first) {
        return first;
    }
    return latest < second ? latest : second;
}

static uint8_t squeeze_percent(const toy_fsr_t *fsr, int filtered_raw)
{
    int distance = filtered_raw - fsr->released_raw;
    int span = fsr->pressed_raw - fsr->released_raw;
    if (span < 0) {
        span = -span;
        distance = -distance;
    }
    if (distance <= 0) {
        return 0;
    }
    if (distance >= span) {
        return 100;
    }
    const int percent = (distance * 100 + span / 2) / span;
    return percent > RELEASE_DEADBAND_PERCENT ? (uint8_t)percent : 0;
}

esp_err_t toy_fsr_read(toy_fsr_t *fsr, uint8_t *amount, uint16_t *raw)
{
    if (!fsr || !amount || !raw) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!fsr->adc) {
        return ESP_ERR_INVALID_STATE;
    }

    int latest;
    const esp_err_t result = adc_oneshot_read(fsr->adc, fsr->channel, &latest);
    if (result != ESP_OK) {
        return result;
    }
    if (latest < 0 || latest > TOY_FSR_RAW_MAX) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    *raw = (uint16_t)latest;
    *amount = squeeze_percent(fsr, median(fsr->older_raw, fsr->previous_raw, latest));
    fsr->older_raw = fsr->previous_raw;
    fsr->previous_raw = *raw;
    return ESP_OK;
}
