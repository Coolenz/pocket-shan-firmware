#include "bsp_power.h"

#include "sdkconfig.h"

#ifdef CONFIG_TOY_BSP_STANDBY_DFS

#include "esp_log.h"
#include "esp_pm.h"

enum { STANDBY_MIN_MHZ = 80 };

static const char *TAG = "bsp_power";
static esp_pm_lock_handle_t active_lock;
static bool active_lock_held;

void bsp_power_init(void)
{
    if (active_lock) {
        return;
    }
    esp_pm_lock_handle_t lock;
    esp_err_t result = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "toy_active", &lock);
    if (result == ESP_OK) {
        result = esp_pm_lock_acquire(lock);
        if (result == ESP_OK) {
            const esp_pm_config_t config = {
                .min_freq_mhz = STANDBY_MIN_MHZ,
                .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
                .light_sleep_enable = false,
            };
            result = esp_pm_configure(&config);
            if (result == ESP_OK) {
                active_lock = lock;
                active_lock_held = true;
                return;
            }
            esp_pm_lock_release(lock);
        }
        esp_pm_lock_delete(lock);
    }
    ESP_LOGW(TAG, "Standby CPU scaling unavailable: %s", esp_err_to_name(result));
}

void bsp_power_set_standby(bool standby)
{
    const bool active = !standby;
    if (!active_lock || active_lock_held == active) {
        return;
    }
    const esp_err_t result = active ? esp_pm_lock_acquire(active_lock) : esp_pm_lock_release(active_lock);
    if (result == ESP_OK) {
        active_lock_held = active;
    } else {
        ESP_LOGW(TAG, "Cannot update standby CPU lock: %s", esp_err_to_name(result));
    }
}

#else

void bsp_power_init(void) {}

void bsp_power_set_standby(bool standby) { (void)standby; }

#endif
