#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "esp_ota_ops.h"
#include "startup.h"

static const esp_partition_t running_app = { .slot = 1 };
static esp_ota_img_states_t reported_state;
static esp_err_t query_result, rollback_result, confirm_result;
static char calls[4];
static size_t call_count;

static void record_call(char name)
{
    assert(call_count + 1 < sizeof(calls));
    calls[call_count++] = name;
}

const esp_partition_t *esp_ota_get_running_partition(void)
{
    return &running_app;
}

esp_err_t esp_ota_get_state_partition(const esp_partition_t *partition, esp_ota_img_states_t *state)
{
    assert(partition == &running_app);
    record_call('Q');
    if (query_result == ESP_OK) {
        *state = reported_state;
    }
    return query_result;
}

esp_err_t esp_ota_mark_app_invalid_rollback_and_reboot(void)
{
    record_call('R');
    return rollback_result;
}

esp_err_t esp_ota_mark_app_valid_cancel_rollback(void)
{
    record_call('C');
    return confirm_result;
}

const char *esp_err_to_name(esp_err_t error)
{
    return error == ESP_ERR_OTA_ROLLBACK_FAILED ? "ESP_ERR_OTA_ROLLBACK_FAILED" : "ESP_FAIL";
}

void test_ota_log(const char *tag, const char *format, ...)
{
    assert(tag != NULL && format != NULL);
}

static void reset(esp_ota_img_states_t state, esp_err_t query, esp_err_t rollback, esp_err_t confirm)
{
    memset(calls, 0, sizeof(calls));
    call_count = 0;
    reported_state = state;
    query_result = query;
    rollback_result = rollback;
    confirm_result = confirm;
}

static void test_live_usb_service(void)
{
    reset(ESP_OTA_IMG_PENDING_VERIFY, ESP_OK, ESP_OK, ESP_OK);
    assert(usb_ota_prepare_boot(USB_OTA_BOOT_READY) == USB_OTA_BOOT_READY);
    assert(strcmp(calls, "QC") == 0);

    reset(ESP_OTA_IMG_PENDING_VERIFY, ESP_OK, ESP_OK, ESP_FAIL);
    assert(usb_ota_prepare_boot(USB_OTA_BOOT_READY) == USB_OTA_BOOT_VERIFY_FAILED);
    assert(strcmp(calls, "QC") == 0);

    // A successful rollback does not return in production. The stub can return to inspect the call sequence.
    reset(ESP_OTA_IMG_PENDING_VERIFY, ESP_OK, ESP_OK, ESP_OK);
    assert(usb_ota_prepare_boot(USB_OTA_BOOT_BSP_FAILED) == USB_OTA_BOOT_BSP_FAILED);
    assert(strcmp(calls, "QR") == 0);

    reset(ESP_OTA_IMG_PENDING_VERIFY, ESP_OK, ESP_ERR_OTA_ROLLBACK_FAILED, ESP_OK);
    assert(usb_ota_prepare_boot(USB_OTA_BOOT_APP_FAILED) == USB_OTA_BOOT_APP_FAILED);
    assert(strcmp(calls, "QRC") == 0);

    reset(ESP_OTA_IMG_PENDING_VERIFY, ESP_OK, ESP_ERR_OTA_ROLLBACK_FAILED, ESP_FAIL);
    assert(usb_ota_prepare_boot(USB_OTA_BOOT_BSP_FAILED) == USB_OTA_BOOT_VERIFY_FAILED);
    assert(strcmp(calls, "QRC") == 0);

    reset(ESP_OTA_IMG_PENDING_VERIFY, ESP_OK, ESP_FAIL, ESP_OK);
    assert(usb_ota_prepare_boot(USB_OTA_BOOT_APP_FAILED) == USB_OTA_BOOT_VERIFY_FAILED);
    assert(strcmp(calls, "QR") == 0);
}

static void test_without_pending_image(void)
{
    const esp_err_t workable[] = {ESP_OK, ESP_ERR_NOT_FOUND, ESP_ERR_NOT_SUPPORTED};
    for (size_t i = 0; i < sizeof(workable) / sizeof(workable[0]); ++i) {
        reset(ESP_OTA_IMG_VALID, workable[i], ESP_OK, ESP_OK);
        assert(usb_ota_prepare_boot(USB_OTA_BOOT_BSP_FAILED) == USB_OTA_BOOT_BSP_FAILED);
        assert(strcmp(calls, "Q") == 0);
    }
    reset(ESP_OTA_IMG_VALID, ESP_FAIL, ESP_OK, ESP_OK);
    assert(usb_ota_prepare_boot(USB_OTA_BOOT_READY) == USB_OTA_BOOT_VERIFY_FAILED);
    assert(strcmp(calls, "Q") == 0);
}

static void test_missing_usb_service(void)
{
    reset(ESP_OTA_IMG_PENDING_VERIFY, ESP_OK, ESP_ERR_OTA_ROLLBACK_FAILED, ESP_OK);
    usb_ota_try_failed_service_rollback();
    assert(strcmp(calls, "QR") == 0);

    reset(ESP_OTA_IMG_VALID, ESP_OK, ESP_OK, ESP_OK);
    usb_ota_try_failed_service_rollback();
    assert(strcmp(calls, "Q") == 0);

    reset(ESP_OTA_IMG_PENDING_VERIFY, ESP_FAIL, ESP_OK, ESP_OK);
    usb_ota_try_failed_service_rollback();
    assert(strcmp(calls, "Q") == 0);
}

int main(void)
{
    test_live_usb_service();
    test_without_pending_image();
    test_missing_usb_service();
    puts("Pending OTA confirmation, rollback, USB rescue and unchanged valid-image states passed");
    return 0;
}
