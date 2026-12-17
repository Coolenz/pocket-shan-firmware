#include "preferences.h"

#include "nvs.h"

enum { SETTINGS_VERSION = 1 };
typedef struct {
    uint8_t version;
    toy_settings_t settings;
} settings_record_t;

_Static_assert(sizeof(settings_record_t) == 20, "Version the stored preferences before changing their layout");

esp_err_t preferences_load(toy_settings_t *settings)
{
    nvs_handle_t handle;
    esp_err_t result = nvs_open("toy_prefs", NVS_READONLY, &handle);
    if (result != ESP_OK) return result;
    settings_record_t record;
    size_t length = sizeof(record);
    result = nvs_get_blob(handle, "values", &record, &length);
    nvs_close(handle);
    if (result != ESP_OK) return result;
    if (length != sizeof(record) || record.version != SETTINGS_VERSION ||
        !toy_preferences_valid(&record.settings.preferences)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *settings = record.settings;
    return ESP_OK;
}

esp_err_t preferences_save(const toy_settings_t *settings)
{
    if (!toy_preferences_valid(&settings->preferences)) return ESP_ERR_INVALID_ARG;
    const settings_record_t record = {.version = SETTINGS_VERSION, .settings = *settings};
    nvs_handle_t handle;
    esp_err_t result = nvs_open("toy_prefs", NVS_READWRITE, &handle);
    if (result != ESP_OK) return result;
    result = nvs_set_blob(handle, "values", &record, sizeof(record));
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    return result;
}
