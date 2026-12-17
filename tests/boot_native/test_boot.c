#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "bsp.h"
#include "bsp_audio.h"
#include "connectivity_ble.h"
#include "esp_log.h"
#include "usb_ota.h"

void app_main(void);

static struct {
    esp_err_t bsp_result;
    esp_err_t app_result;
    esp_err_t microphone_result;
    esp_err_t usb_result;
    usb_ota_boot_status_t status;
    const usb_ota_pcm_source_t *source;
    const usb_ota_update_guard_t *guard;
    bool (*read_ble_status)(usb_ota_ble_status_t *status);
    bool ble_available;
    bool sleep_enabled;
    char calls[8];
    size_t call_count;
    unsigned logged_errors;
    bool storage_busy;
    bool update_reserved;
} boot;

static void note_call(char name)
{
    assert(boot.call_count + 1 < sizeof(boot.calls));
    boot.calls[boot.call_count++] = name;
}

esp_err_t bsp_init(void)
{
    note_call('B');
    return boot.bsp_result;
}

esp_err_t app_start(void)
{
    note_call('A');
    boot.storage_busy = true;
    return boot.app_result;
}

esp_err_t app_check_startup_microphone(void)
{
    note_call('M');
    return boot.microphone_result;
}

void app_enable_idle_sleep(void)
{
    assert(boot.status == USB_OTA_BOOT_READY && boot.usb_result == ESP_OK && strchr(boot.calls, 'U'));
    boot.sleep_enabled = true;
}

bool app_reserve_firmware_update(void)
{
    assert(strchr(boot.calls, 'A') && strchr(boot.calls, 'U'));
    if (boot.storage_busy || boot.update_reserved) {
        return false;
    }
    boot.update_reserved = true;
    return true;
}

bool app_reserve_usb_capture(void)
{
    assert(0 && "The boot path must only register microphone callbacks");
    return false;
}

void app_release_usb_capture(void)
{
    assert(0 && "The boot path must only register microphone callbacks");
}

void app_release_firmware_update(void)
{
    assert(boot.update_reserved);
    boot.update_reserved = false;
}

esp_err_t bsp_mic_record_begin(size_t count)
{
    (void)count;
    assert(0 && "The boot path must only register microphone callbacks");
    return ESP_FAIL;
}

size_t bsp_mic_record_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms)
{
    (void)pcm;
    (void)capacity;
    (void)timeout_ms;
    assert(0 && "The boot path must only register microphone callbacks");
    return 0;
}

esp_err_t bsp_mic_record_end(void)
{
    assert(0 && "The boot path must only register microphone callbacks");
    return ESP_FAIL;
}

void usb_ota_set_pcm_source(const usb_ota_pcm_source_t *source)
{
    note_call('P');
    boot.source = source;
}

void usb_ota_set_update_guard(const usb_ota_update_guard_t *guard)
{
    note_call('G');
    boot.guard = guard;
}

void usb_ota_set_ble_status(bool (*read_status)(usb_ota_ble_status_t *status))
{
    note_call('L');
    boot.read_ble_status = read_status;
}

bool connectivity_ble_get_status(connectivity_ble_status_t *out)
{
    assert(strchr(boot.calls, 'U'));
    *out = (connectivity_ble_status_t){
        .address = {1, 2, 3, 4, 5, 6}, .synced = true, .advertising = true,
        .interval_ms = 250, .starts = 7, .last_error = -3,
    };
    return boot.ble_available;
}

esp_err_t usb_ota_start(usb_ota_boot_status_t status)
{
    assert((boot.read_ble_status != NULL) == (status == USB_OTA_BOOT_READY));
    note_call('U');
    boot.status = status;
    return boot.usb_result;
}

const char *esp_err_to_name(esp_err_t error)
{
    return error == ESP_ERR_NO_MEM ? "ESP_ERR_NO_MEM" : "ESP_FAIL";
}

void test_esp_log_error(const char *tag, const char *format, ...)
{
    assert(tag != NULL && format != NULL);
    ++boot.logged_errors;
}

_Noreturn void test_esp_error_check_failed(esp_err_t error)
{
    fprintf(stderr, "Unexpected fatal boot error: %s\n", esp_err_to_name(error));
    exit(EXIT_FAILURE);
}

static void simulate_boot(esp_err_t bsp_result, esp_err_t app_result, esp_err_t microphone_result, esp_err_t usb_result)
{
    memset(&boot, 0, sizeof(boot));
    boot.bsp_result = bsp_result;
    boot.app_result = app_result;
    boot.microphone_result = microphone_result;
    boot.usb_result = usb_result;
    app_main();
    assert(boot.sleep_enabled == (boot.status == USB_OTA_BOOT_READY && usb_result == ESP_OK));
}

static void test_healthy_boot(void)
{
    simulate_boot(ESP_OK, ESP_OK, ESP_OK, ESP_OK);
    assert(strcmp(boot.calls, "BAGMPLU") == 0);
    assert(boot.status == USB_OTA_BOOT_READY);
    assert(boot.logged_errors == 0);
    assert(boot.source != NULL && boot.source->sample_rate == 48000 && boot.source->sample_bytes == 3);
    assert(boot.source->begin == bsp_mic_record_begin && boot.source->read == bsp_mic_record_read);
    assert(boot.source->end == bsp_mic_record_end);
    assert(boot.source->reserve == app_reserve_usb_capture && boot.source->release == app_release_usb_capture);
    assert(boot.guard && boot.guard->reserve == app_reserve_firmware_update && boot.guard->release == app_release_firmware_update);
    usb_ota_ble_status_t status;
    assert(!boot.read_ble_status(&status));
    boot.ble_available = true;
    assert(boot.read_ble_status(&status));
    assert(memcmp(status.address, "\x01\x02\x03\x04\x05\x06", 6) == 0);
    assert(status.synced && status.advertising && !status.connected);
    assert(status.interval_ms == 250 && status.starts == 7 && status.last_error == -3);
}

static void test_bsp_failure(void)
{
    simulate_boot(ESP_FAIL, ESP_OK, ESP_OK, ESP_OK);
    assert(strcmp(boot.calls, "BU") == 0 && boot.status == USB_OTA_BOOT_BSP_FAILED);
    assert(boot.logged_errors == 1 && boot.source == NULL && boot.guard == NULL);
}

static void test_app_failure_protects_storage_already_starting(void)
{
    const esp_err_t failures[] = { ESP_FAIL, ESP_ERR_NO_MEM, ESP_ERR_TIMEOUT };
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
        simulate_boot(ESP_OK, failures[i], ESP_OK, ESP_OK);
        assert(strcmp(boot.calls, "BAGU") == 0 && boot.status == USB_OTA_BOOT_APP_FAILED);
        assert(boot.logged_errors == 1 && boot.source == NULL);
        assert(boot.guard && boot.guard->reserve == app_reserve_firmware_update &&
               boot.guard->release == app_release_firmware_update);
        assert(!boot.guard->reserve() && !boot.update_reserved);
        boot.storage_busy = false;
        assert(boot.guard->reserve() && boot.update_reserved);
        boot.guard->release();
        assert(!boot.update_reserved);
    }
}

static void test_failed_microphone_keeps_device_available_for_usb_recovery(void)
{
    const esp_err_t failures[] = { ESP_ERR_INVALID_STATE, ESP_ERR_TIMEOUT };
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
        simulate_boot(ESP_OK, ESP_OK, failures[i], ESP_OK);
        assert(strncmp(boot.calls, "BA", 2) == 0 && strcmp(boot.calls + 4, "U") == 0);
        assert(strchr(boot.calls, 'M') && strchr(boot.calls, 'G'));
        assert(boot.status == USB_OTA_BOOT_APP_FAILED && boot.logged_errors == 1);
        assert(boot.source == NULL && boot.guard != NULL);
        assert(boot.guard->reserve == app_reserve_firmware_update && boot.guard->release == app_release_firmware_update);
    }
}

static void test_usb_failure_returns(void)
{
    simulate_boot(ESP_OK, ESP_OK, ESP_OK, ESP_ERR_NO_MEM);
    assert(strcmp(boot.calls, "BAGMPLU") == 0 && boot.status == USB_OTA_BOOT_READY);
    assert(boot.logged_errors == 1);

    simulate_boot(ESP_FAIL, ESP_OK, ESP_OK, ESP_ERR_NO_MEM);
    assert(strcmp(boot.calls, "BU") == 0 && boot.status == USB_OTA_BOOT_BSP_FAILED);
    assert(boot.logged_errors == 2 && boot.source == NULL);

    simulate_boot(ESP_OK, ESP_FAIL, ESP_OK, ESP_ERR_NO_MEM);
    assert(strcmp(boot.calls, "BAGU") == 0 && boot.status == USB_OTA_BOOT_APP_FAILED);
    assert(boot.logged_errors == 2 && boot.source == NULL && boot.guard != NULL);
}

int main(void)
{
    test_healthy_boot();
    test_bsp_failure();
    test_app_failure_protects_storage_already_starting();
    test_failed_microphone_keeps_device_available_for_usb_recovery();
    test_usb_failure_returns();
    puts("Firmware startup order, PCM contract, USB recovery and nonfatal USB errors passed");
    return 0;
}
