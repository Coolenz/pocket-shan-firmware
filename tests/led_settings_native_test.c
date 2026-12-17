#include <assert.h>
#include <string.h>

#include "led_settings.h"
#include "preferences.h"
#include "nvs.h"

static uint8_t pixel_count = 9;
static bsp_led_layout_t active_layout;
static uint8_t active_origin;
static uint8_t stored[20], staged[20];
static size_t stored_size, staged_size;
static bool namespace_exists, handle_open, fail_commit;

uint8_t bsp_led_count(void) { return pixel_count; }
bsp_led_layout_t bsp_led_default_layout(void) { return BSP_LIGHT_UNIFORM; }
uint8_t bsp_led_default_origin(void) { return 0; }

void bsp_led_set_layout(bsp_led_layout_t layout, uint8_t origin)
{
    active_layout = layout;
    active_origin = origin;
}

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle)
{
    assert((!strcmp(name, "led_config") || !strcmp(name, "toy_prefs")) && !handle_open);
    if (mode == NVS_READONLY && !namespace_exists) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    namespace_exists = true;
    handle_open = true;
    *handle = 1;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *data, size_t *size)
{
    assert(handle_open && handle == 1 && strcmp(key, "values") == 0);
    if (!stored_size) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    assert(stored_size <= *size);
    memcpy(data, stored, stored_size);
    *size = stored_size;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *data, size_t size)
{
    assert(handle_open && handle == 1 && strcmp(key, "values") == 0 && (size == 5 || size == 20));
    staged_size = size;
    memcpy(staged, data, size);
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    assert(handle_open && handle == 1);
    if (fail_commit) {
        return ESP_FAIL;
    }
    memcpy(stored, staged, staged_size);
    stored_size = staged_size;
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle)
{
    assert(handle_open && handle == 1);
    handle_open = false;
}

static void expect_settings(led_settings_t actual, led_settings_t expected)
{
    assert(actual.layout == expected.layout && actual.scale == expected.scale &&
           actual.halo == expected.halo && actual.origin == expected.origin);
}

int main(void)
{
    const led_settings_t defaults = {BSP_LIGHT_UNIFORM, 100, 30, 0};
    const led_settings_t custom = {BSP_LIGHT_GRID, 50, 50, 8};
    led_settings_t loaded;
    assert(led_settings_load(&loaded) == ESP_ERR_NVS_NOT_FOUND);
    expect_settings(loaded, defaults);
    assert(!namespace_exists && !handle_open);
    assert(led_settings_save(&custom) == ESP_OK && !handle_open);
    assert(led_settings_load(&loaded) == ESP_OK && !handle_open);
    expect_settings(loaded, custom);

    pixel_count = 8;
    assert(led_settings_load(&loaded) == ESP_ERR_INVALID_RESPONSE);
    expect_settings(loaded, defaults);
    pixel_count = 9;
    stored[0] = 42;
    assert(led_settings_load(&loaded) == ESP_ERR_INVALID_RESPONSE);
    expect_settings(loaded, defaults);
    stored_size = 3;
    assert(led_settings_load(&loaded) == ESP_ERR_INVALID_RESPONSE);
    expect_settings(loaded, defaults);
    assert(led_settings_save(&(led_settings_t){BSP_LIGHT_RING, 100, 0, 0}) == ESP_ERR_INVALID_ARG);
    fail_commit = true;
    assert(led_settings_save(&custom) == ESP_FAIL && !handle_open);

    led_settings_apply(&custom);
    assert(active_layout == BSP_LIGHT_GRID && active_origin == 8);
    const uint8_t halos[] = {0, 30, 65, 100};
    const uint8_t expected[] = {0, 50, 75, 100};
    for (unsigned i = 0; i < sizeof(halos); ++i) {
        bsp_outputs_t frame = {10, 20, 30, 91, halos[i], true};
        led_settings_render(&custom, &frame);
        assert(frame.brightness == 46 && frame.halo == expected[i]);
        assert(frame.red == 10 && frame.green == 20 && frame.blue == 30 && frame.motor);
    }
    bsp_outputs_t uniform = {.brightness = 77, .halo = 30};
    led_settings_render(&(led_settings_t){BSP_LIGHT_UNIFORM, 0, 80, 0}, &uniform);
    assert(uniform.brightness == 0 && uniform.halo == 30);
    fail_commit = false;
    const toy_settings_t saved = {.preferences = {45, 0, 0, 85, 1, 0, 30}, .palette = {{{1, 2, 3}}}};
    toy_settings_t readback = {0};
    assert(preferences_save(&saved) == ESP_OK && !handle_open);
    assert(preferences_load(&readback) == ESP_OK && !memcmp(&readback, &saved, sizeof(saved)));
    stored[3] = 85; // lower and upper limits coincide
    assert(preferences_load(&readback) == ESP_ERR_INVALID_RESPONSE && readback.preferences.minimum == 0);
    stored_size = 19;
    assert(preferences_load(&readback) == ESP_ERR_INVALID_RESPONSE && !handle_open);
    fail_commit = true;
    assert(preferences_save(&saved) == ESP_FAIL && !handle_open);
    return 0;
}
