#include "toy_battery.h"

#include "esp_adc/adc_cali_scheme.h"

// ESP32-S3 datasheet section 5.5 gives a 2900 mV calibrated range at 12 dB.
enum { ADC_RAW_MAX = 4095, ADC_INPUT_MAX_MV = 2900 };

esp_err_t toy_battery_init(toy_battery_t *battery, adc_oneshot_unit_handle_t adc1, int gpio,
                           unsigned divider_num, unsigned divider_den, uint16_t empty_mv, uint16_t full_mv)
{
    if (!battery || !adc1 || !divider_den || divider_num < divider_den || !empty_mv || full_mv <= empty_mv ||
        (uint64_t)full_mv * divider_den > (uint64_t)ADC_INPUT_MAX_MV * divider_num) {
        return ESP_ERR_INVALID_ARG;
    }
    if (battery->adc || battery->calibration) {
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

    const adc_cali_curve_fitting_config_t calibration_config = {
        .unit_id = unit, .chan = channel, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12,
    };
    adc_cali_handle_t calibration;
    result = adc_cali_create_scheme_curve_fitting(&calibration_config, &calibration);
    if (result != ESP_OK) {
        return result;
    }

    const adc_oneshot_chan_cfg_t channel_config = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12 };
    result = adc_oneshot_config_channel(adc1, channel, &channel_config);
    if (result != ESP_OK) {
        adc_cali_delete_scheme_curve_fitting(calibration);
        return result;
    }

    *battery = (toy_battery_t){
        .adc = adc1, .calibration = calibration, .channel = channel,
        .divider_num = divider_num, .divider_den = divider_den, .empty_mv = empty_mv, .full_mv = full_mv,
    };
    return ESP_OK;
}

static uint8_t battery_percent(const toy_battery_t *battery, uint16_t voltage_mv)
{
    if (voltage_mv <= battery->empty_mv) {
        return 0;
    }
    if (voltage_mv >= battery->full_mv) {
        return 100;
    }
    const unsigned span = (unsigned)battery->full_mv - battery->empty_mv;
    const unsigned offset = (unsigned)voltage_mv - battery->empty_mv;
    return (uint8_t)((offset * 100 + span / 2) / span);
}

esp_err_t toy_battery_read(const toy_battery_t *battery, uint16_t *battery_mv, uint8_t *amount)
{
    if (!battery || !battery_mv || !amount) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!battery->adc || !battery->calibration) {
        return ESP_ERR_INVALID_STATE;
    }

    int raw;
    esp_err_t result = adc_oneshot_read(battery->adc, battery->channel, &raw);
    if (result != ESP_OK) {
        return result;
    }
    if (raw <= 0 || raw >= ADC_RAW_MAX) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    int adc_mv;
    result = adc_cali_raw_to_voltage(battery->calibration, raw, &adc_mv);
    if (result != ESP_OK) {
        return result;
    }
    if (adc_mv <= 0 || adc_mv > ADC_INPUT_MAX_MV) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const uint64_t scaled_numerator = (uint64_t)adc_mv * battery->divider_num + battery->divider_den / 2;
    const uint64_t voltage_mv = scaled_numerator / battery->divider_den;
    if (voltage_mv >= UINT16_MAX) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    *battery_mv = (uint16_t)voltage_mv;
    *amount = battery_percent(battery, *battery_mv);
    return ESP_OK;
}

esp_err_t toy_battery_deinit(toy_battery_t *battery)
{
    if (!battery) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!battery->calibration) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t result = adc_cali_delete_scheme_curve_fitting(battery->calibration);
    if (result == ESP_OK) {
        *battery = (toy_battery_t){0};
    }
    return result;
}
