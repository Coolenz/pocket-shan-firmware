#include "startup.h"

#include <stdbool.h>

#include "esp_log.h"
#include "esp_ota_ops.h"

static const char *TAG = "usb_ota";

static esp_err_t pending_boot(bool *pending)
{
    esp_ota_img_states_t state;
    const esp_err_t result = esp_ota_get_state_partition(esp_ota_get_running_partition(), &state);
    if (result == ESP_OK) {
        *pending = state == ESP_OTA_IMG_PENDING_VERIFY;
        return ESP_OK;
    }
    if (result == ESP_ERR_NOT_FOUND || result == ESP_ERR_NOT_SUPPORTED) {
        *pending = false;
        return ESP_OK;
    }
    ESP_LOGE(TAG, "Cannot read running OTA state: %s", esp_err_to_name(result));
    return result;
}

usb_ota_boot_status_t usb_ota_prepare_boot(usb_ota_boot_status_t status)
{
    bool pending;
    if (pending_boot(&pending) != ESP_OK) {
        return USB_OTA_BOOT_VERIFY_FAILED;
    }
    if (!pending) {
        return status;
    }

    if (status != USB_OTA_BOOT_READY) {
        ESP_LOGW(TAG, "Startup failed for the pending image; trying to roll back");
        const esp_err_t rollback = esp_ota_mark_app_invalid_rollback_and_reboot();
        if (rollback == ESP_OK) {
            return status;
        }
        if (rollback != ESP_ERR_OTA_ROLLBACK_FAILED) {
            ESP_LOGE(TAG, "Cannot roll back the pending image: %s", esp_err_to_name(rollback));
            return USB_OTA_BOOT_VERIFY_FAILED;
        }
        // esp_ota_begin rejects pending images even when the other slot is empty.
        ESP_LOGW(TAG, "No usable rollback image found; retaining the running image for USB recovery");
    }

    const esp_err_t confirm = esp_ota_mark_app_valid_cancel_rollback();
    if (confirm != ESP_OK) {
        ESP_LOGE(TAG, "Cannot confirm the running OTA image: %s", esp_err_to_name(confirm));
        return USB_OTA_BOOT_VERIFY_FAILED;
    }
    return status;
}

void usb_ota_try_failed_service_rollback(void)
{
    bool pending;
    if (pending_boot(&pending) != ESP_OK || !pending) {
        return;
    }
    ESP_LOGW(TAG, "USB service unavailable for the pending image; trying to roll back");
    const esp_err_t rollback = esp_ota_mark_app_invalid_rollback_and_reboot();
    if (rollback != ESP_OK) {
        ESP_LOGE(TAG, "Cannot roll back after USB startup failure: %s", esp_err_to_name(rollback));
    }
}
