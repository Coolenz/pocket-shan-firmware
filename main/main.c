#include "app.h"
#include "bsp.h"
#include "bsp_audio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "usb_ota.h"

static const usb_ota_pcm_source_t microphone = {
    .sample_rate = BSP_MIC_SAMPLE_RATE,
    .sample_bytes = BSP_MIC_SAMPLE_BYTES,
    .begin = bsp_mic_record_begin,
    .read = bsp_mic_record_read,
    .end = bsp_mic_record_end,
    .reserve = app_reserve_usb_capture,
    .release = app_release_usb_capture,
};

static const usb_ota_update_guard_t update_guard = {
    .reserve = app_reserve_firmware_update,
    .release = app_release_firmware_update,
};

void app_main(void)
{
    usb_ota_boot_status_t status = USB_OTA_BOOT_READY;
    esp_err_t result = bsp_init();
    if (result != ESP_OK) {
        ESP_LOGE("startup", "BSP initialization failed: %s", esp_err_to_name(result));
        status = USB_OTA_BOOT_BSP_FAILED;
    } else {
        result = app_start();
        // The recording store can still be mounting after a later application startup failure.
        usb_ota_set_update_guard(&update_guard);
        if (result != ESP_OK) {
            ESP_LOGE("startup", "Application startup failed: %s", esp_err_to_name(result));
            status = USB_OTA_BOOT_APP_FAILED;
        } else {
            result = app_check_startup_microphone();
            if (result != ESP_OK) {
                ESP_LOGE("startup", "Microphone startup check failed: %s", esp_err_to_name(result));
                status = USB_OTA_BOOT_APP_FAILED;
            }
        }
    }
    if (status == USB_OTA_BOOT_READY) {
        usb_ota_set_pcm_source(&microphone);
    }
    result = usb_ota_start(status);
    if (result != ESP_OK) {
        ESP_LOGE("startup", "USB OTA startup failed: %s", esp_err_to_name(result));
    }
}
