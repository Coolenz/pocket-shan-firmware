#include "led_settings.h"

#include "nvs.h"

enum { RECORD_VERSION = 1, RECORD_BYTES = 5, DEFAULT_HALO = 30, MAX_PERCENT = 100 };

static const char *const settings_namespace = "led_config";
static const char *const settings_key = "values";

led_settings_t led_settings_default(void)
{
    return (led_settings_t){
        .layout = bsp_led_default_layout(), .scale = MAX_PERCENT,
        .halo = DEFAULT_HALO, .origin = bsp_led_default_origin(),
    };
}

bool led_settings_valid(const led_settings_t *settings)
{
    const uint8_t count = bsp_led_count();
    return settings && settings->layout <= BSP_LIGHT_GRID && settings->scale <= MAX_PERCENT &&
           settings->halo > 0 && settings->halo <= MAX_PERCENT && settings->origin < count &&
           (settings->layout != BSP_LIGHT_GRID || count == 9);
}

esp_err_t led_settings_load(led_settings_t *settings)
{
    if (!settings) {
        return ESP_ERR_INVALID_ARG;
    }
    *settings = led_settings_default();
    if (!bsp_led_count()) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    nvs_handle_t handle;
    esp_err_t result = nvs_open(settings_namespace, NVS_READONLY, &handle);
    if (result != ESP_OK) {
        return result;
    }
    uint8_t record[RECORD_BYTES];
    size_t length = sizeof(record);
    result = nvs_get_blob(handle, settings_key, record, &length);
    nvs_close(handle);
    if (result != ESP_OK) {
        return result;
    }
    if (length != sizeof(record) || record[0] != RECORD_VERSION) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const led_settings_t saved = {.layout = record[1], .scale = record[2], .halo = record[3], .origin = record[4]};
    if (!led_settings_valid(&saved)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *settings = saved;
    return ESP_OK;
}

esp_err_t led_settings_save(const led_settings_t *settings)
{
    if (!led_settings_valid(settings)) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t record[RECORD_BYTES] = {
        RECORD_VERSION, settings->layout, settings->scale, settings->halo, settings->origin,
    };
    nvs_handle_t handle;
    esp_err_t result = nvs_open(settings_namespace, NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        result = nvs_set_blob(handle, settings_key, record, sizeof(record));
        if (result == ESP_OK) {
            result = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    return result;
}

void led_settings_apply(const led_settings_t *settings)
{
    bsp_led_set_layout((bsp_led_layout_t)settings->layout, settings->origin);
}

void led_settings_render(const led_settings_t *settings, bsp_outputs_t *output)
{
    output->brightness = (output->brightness * settings->scale + MAX_PERCENT / 2) / MAX_PERCENT;
    if (settings->layout != BSP_LIGHT_UNIFORM && output->halo > 0 && output->halo < MAX_PERCENT) {
        const unsigned progress = output->halo > DEFAULT_HALO ? output->halo - DEFAULT_HALO : 0;
        const unsigned span = MAX_PERCENT - DEFAULT_HALO;
        output->halo = settings->halo + (progress * (MAX_PERCENT - settings->halo) + span / 2) / span;
    }
}
