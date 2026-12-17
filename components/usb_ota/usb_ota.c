#include "usb_ota.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bootloader_common.h"
#include "driver/usb_serial_jtag.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "startup.h"

enum {
    CHUNK_SIZE = 4096,
    CHUNK_TIMEOUT_MS = 5000,
    START_ATTEMPTS = 3,
    START_RETRY_MS = 100,
    SHA256_SIZE = 32,
    SHA256_HEX_SIZE = 2 * SHA256_SIZE + 1,
    AUDIO_SECONDS = 10,
    AUDIO_BLOCK_SAMPLES = 960,
    AUDIO_MAX_SAMPLE_BYTES = 3,
};

static const char *TAG = "usb_ota";
static uint8_t chunk[CHUNK_SIZE];
static uint8_t audio_block[AUDIO_BLOCK_SAMPLES * AUDIO_MAX_SAMPLE_BYTES];
static const usb_ota_pcm_source_t *pcm_source;
static const usb_ota_update_guard_t *update_guard;
static bool (*read_ble_status)(usb_ota_ble_status_t *status);

static bool send_bytes(const void *bytes, size_t size)
{
    return usb_serial_jtag_write_bytes(bytes, size, pdMS_TO_TICKS(1000)) == size;
}

static bool send_reply(const char *reply)
{
    return send_bytes(reply, strlen(reply));
}

static void send_error(esp_err_t error)
{
    char reply[80];
    snprintf(reply, sizeof(reply), "UOTA ERROR %s\n", esp_err_to_name(error));
    send_reply(reply);
}

static int hex_digit(char digit)
{
    if (digit >= '0' && digit <= '9') {
        return digit - '0';
    }
    if (digit >= 'a' && digit <= 'f') {
        return digit - 'a' + 10;
    }
    return -1;
}

static bool parse_sha256(const char *hex, uint8_t digest[SHA256_SIZE])
{
    if (strlen(hex) != SHA256_HEX_SIZE - 1) {
        return false;
    }
    for (size_t i = 0; i < SHA256_SIZE; ++i) {
        const int high = hex_digit(hex[2 * i]);
        const int low = hex_digit(hex[2 * i + 1]);
        if (high < 0 || low < 0) {
            return false;
        }
        digest[i] = (uint8_t)((high << 4) | low);
    }
    return true;
}

static esp_err_t read_chunk(size_t size)
{
    TimeOut_t timeout;
    TickType_t remaining = pdMS_TO_TICKS(CHUNK_TIMEOUT_MS);
    vTaskSetTimeOutState(&timeout);
    size_t received = 0;
    while (received < size) {
        const int count = usb_serial_jtag_read_bytes(chunk + received, size - received, remaining);
        if (count <= 0) {
            return ESP_ERR_TIMEOUT;
        }
        received += count;
        if (received < size && xTaskCheckForTimeOut(&timeout, &remaining) == pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
}

static bool valid_app_prefix(size_t first_count, size_t image_size)
{
    const size_t descriptor_offset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    if (first_count < descriptor_offset + sizeof(esp_app_desc_t)) {
        return false;
    }
    esp_image_header_t header;
    esp_image_segment_header_t first_segment;
    uint32_t descriptor_magic;
    memcpy(&header, chunk, sizeof(header));
    memcpy(&first_segment, chunk + sizeof(header), sizeof(first_segment));
    memcpy(&descriptor_magic, chunk + descriptor_offset, sizeof(descriptor_magic));

    if (header.magic != ESP_IMAGE_HEADER_MAGIC || header.segment_count == 0 ||
        header.segment_count > ESP_IMAGE_MAX_SEGMENTS || header.hash_appended > 1 ||
        first_segment.data_len < sizeof(esp_app_desc_t) || first_segment.data_len % 4 != 0 ||
        first_segment.data_len > image_size - descriptor_offset || descriptor_magic != ESP_APP_DESC_MAGIC_WORD) {
        return false;
    }

    // Even with empty remaining segments, the image needs their headers and the aligned checksum.
    const size_t segment_end = descriptor_offset + first_segment.data_len +
                               (header.segment_count - 1) * sizeof(esp_image_segment_header_t);
    const size_t checksum_end = (segment_end + 16) & ~(size_t)15;
    return checksum_end + (header.hash_appended ? SHA256_SIZE : 0) <= image_size &&
           bootloader_common_check_chip_validity(&header, ESP_IMAGE_APPLICATION) == ESP_OK;
}

static esp_err_t receive_image(const esp_partition_t *target, size_t size,
                               const uint8_t expected_sha[SHA256_SIZE])
{
    if (!send_reply("UOTA READY\n")) {
        return ESP_ERR_TIMEOUT;
    }
    const size_t first_count = size < CHUNK_SIZE ? size : CHUNK_SIZE;
    esp_err_t result = read_chunk(first_count);
    if (result != ESP_OK) {
        return result;
    }
    // esp_ota_begin may invalidate the fallback OTA entry even with sequential writes.
    if (!valid_app_prefix(first_count, size)) {
        return ESP_ERR_OTA_VALIDATE_FAILED;
    }

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    if (mbedtls_sha256_starts(&sha, 0) != 0) {
        mbedtls_sha256_free(&sha);
        return ESP_FAIL;
    }
    esp_ota_handle_t ota;
    result = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &ota);
    if (result != ESP_OK) {
        mbedtls_sha256_free(&sha);
        return result;
    }

    for (size_t received = 0; received < size;) {
        const size_t remaining = size - received;
        const size_t count = remaining < CHUNK_SIZE ? remaining : CHUNK_SIZE;
        if (received != 0) {
            result = read_chunk(count);
            if (result != ESP_OK) {
                goto abort;
            }
        }
        if (mbedtls_sha256_update(&sha, chunk, count) != 0) {
            result = ESP_FAIL;
            goto abort;
        }
        result = esp_ota_write(ota, chunk, count);
        if (result != ESP_OK) {
            goto abort;
        }
        received += count;
        if (received < size && !send_reply("UOTA NEXT\n")) {
            result = ESP_ERR_TIMEOUT;
            goto abort;
        }
    }

    uint8_t actual_sha[SHA256_SIZE];
    if (mbedtls_sha256_finish(&sha, actual_sha) != 0) {
        result = ESP_FAIL;
        goto abort;
    }
    if (memcmp(actual_sha, expected_sha, SHA256_SIZE) != 0) {
        result = ESP_ERR_INVALID_CRC;
        goto abort;
    }

    mbedtls_sha256_free(&sha);
    result = esp_ota_end(ota);
    return result == ESP_OK ? esp_ota_set_boot_partition(target) : result;

abort:
    mbedtls_sha256_free(&sha);
    esp_ota_abort(ota);
    return result;
}

static void send_recording_pcm(const usb_ota_pcm_source_t *source)
{
    const unsigned width = source->sample_bytes;
    const size_t total = AUDIO_SECONDS * source->sample_rate;
    esp_err_t result = source->begin(total);
    if (result != ESP_OK) {
        send_error(result);
        return;
    }

    char reply[64];
    snprintf(reply, sizeof(reply), "UOTA AUDIO %lu %u %u\n", (unsigned long)source->sample_rate,
             (unsigned)total, width);
    if (!send_reply(reply)) {
        source->end();
        return;
    }

    size_t sent = 0;
    while (sent < total) {
        const size_t remaining = total - sent;
        const size_t capacity = remaining < AUDIO_BLOCK_SAMPLES ? remaining : AUDIO_BLOCK_SAMPLES;
        const size_t count = source->read(audio_block, capacity, 1000);
        if (count == 0) {
            break;
        }
        const uint16_t header = count;
        if (count > capacity || !send_bytes(&header, sizeof(header)) || !send_bytes(audio_block, count * width)) {
            source->end();
            return;
        }
        sent += count;
    }

    result = source->end();
    const uint16_t terminator = 0;
    if (!send_bytes(&terminator, sizeof(terminator))) {
        return;
    }
    if (result == ESP_OK && sent == total) {
        send_reply("UOTA AUDIO END\n");
    } else {
        send_error(result == ESP_OK ? ESP_ERR_TIMEOUT : result);
    }
}

static void send_recording(void)
{
    const usb_ota_pcm_source_t *source = pcm_source;
    if (!source || !source->sample_rate || source->sample_bytes < 2 ||
        source->sample_bytes > AUDIO_MAX_SAMPLE_BYTES || (!!source->reserve != !!source->release)) {
        send_error(ESP_ERR_NOT_SUPPORTED);
        return;
    }
    if (source->reserve && !source->reserve()) {
        send_reply("UOTA ERROR MIC_BUSY\n");
        return;
    }
    send_recording_pcm(source);
    if (source->release) {
        source->release();
    }
}

static const char *startup_suffix(usb_ota_boot_status_t status)
{
    switch (status) {
    case USB_OTA_BOOT_READY: return "";
    case USB_OTA_BOOT_BSP_FAILED: return " RECOVERY_BSP";
    case USB_OTA_BOOT_APP_FAILED: return " RECOVERY_APP";
    case USB_OTA_BOOT_VERIFY_FAILED: return " RECOVERY_VERIFY";
    }
    return " RECOVERY_VERIFY";
}

static void send_layout(void)
{
    const esp_partition_t *ota0 = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                                           ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    const esp_partition_t *ota1 = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                                           ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
    const esp_partition_t *audio = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                            ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "audio");
    char reply[96];
    snprintf(reply, sizeof(reply), "UOTA LAYOUT 1 %lu %lu %lu %lu %lu %lu\n",
             (unsigned long)(ota0 ? ota0->address : 0), (unsigned long)(ota0 ? ota0->size : 0),
             (unsigned long)(ota1 ? ota1->address : 0), (unsigned long)(ota1 ? ota1->size : 0),
             (unsigned long)(audio ? audio->address : 0), (unsigned long)(audio ? audio->size : 0));
    send_reply(reply);
}

static void send_ble_status(usb_ota_boot_status_t status)
{
    usb_ota_ble_status_t ble = {0};
    if (status != USB_OTA_BOOT_READY || !read_ble_status || !read_ble_status(&ble)) {
        send_error(ESP_ERR_NOT_SUPPORTED);
        return;
    }
    const uint8_t *mac = ble.address;
    char reply[96];
    snprintf(reply, sizeof(reply), "UOTA BLE 1 %02X:%02X:%02X:%02X:%02X:%02X %d %d %d %u %lu %d\n",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], ble.synced, ble.advertising, ble.connected,
             (unsigned)ble.interval_ms, (unsigned long)ble.starts, ble.last_error);
    send_reply(reply);
}

static void handle_command(const char *command, usb_ota_boot_status_t status)
{
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL || target == esp_ota_get_running_partition()) {
        send_error(ESP_ERR_NOT_FOUND);
        return;
    }
    if (strcmp(command, "UOTA INFO") == 0) {
        const esp_app_desc_t *app = esp_app_get_description();
        const char hex[] = "0123456789abcdef";
        char sha[SHA256_HEX_SIZE];
        char reply[128];
        for (size_t i = 0; i < SHA256_SIZE; ++i) {
            sha[2 * i] = hex[app->app_elf_sha256[i] >> 4];
            sha[2 * i + 1] = hex[app->app_elf_sha256[i] & 0x0f];
        }
        sha[sizeof(sha) - 1] = '\0';
        snprintf(reply, sizeof(reply), "UOTA INFO 1 %s %lu %s%s\n",
                 esp_ota_get_running_partition()->label, (unsigned long)target->size, sha, startup_suffix(status));
        send_reply(reply);
        return;
    }

    const char *size_text = command + strlen("UOTA BEGIN ");
    char *end;
    errno = 0;
    const unsigned long size = strtoul(size_text, &end, 10);
    uint8_t expected_sha[SHA256_SIZE];
    if (*size_text < '0' || *size_text > '9' || errno == ERANGE || size == 0 ||
        size > target->size || *end != ' ' || !parse_sha256(end + 1, expected_sha)) {
        send_error(ESP_ERR_INVALID_ARG);
        return;
    }

    // App startup may succeed before a microphone self-test selects USB recovery.
    const usb_ota_update_guard_t *guard = update_guard;
    if (guard && !guard->reserve()) {
        send_reply("UOTA ERROR RECORDING\n");
        return;
    }
    const esp_err_t result = receive_image(target, size, expected_sha);
    if (result != ESP_OK) {
        if (guard) {
            guard->release();
        }
        send_error(result);
        return;
    }
    // Keep the reservation until reboot, including while the final reply is on its way.
    send_reply("UOTA DONE\n");
    usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(1000));
    esp_restart();
}

static void ota_task(void *arg)
{
    const usb_ota_boot_status_t status = usb_ota_prepare_boot((usb_ota_boot_status_t)(uintptr_t)arg);

    char line[100];
    size_t used = 0;
    for (;;) {
        uint8_t byte;
        if (usb_serial_jtag_read_bytes(&byte, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (byte == '\n') {
            const size_t length = used;
            used = 0;
            if (length == 0 || length >= sizeof(line)) {
                continue;
            }
            line[length] = '\0';
            if (strcmp(line, "UOTA LAYOUT") == 0) {
                send_layout();
            } else if (strcmp(line, "UOTA BLE") == 0) {
                send_ble_status(status);
            } else if (strcmp(line, "UOTA RECORD") == 0) {
                if (status == USB_OTA_BOOT_READY) {
                    send_recording();
                } else {
                    send_error(ESP_ERR_NOT_SUPPORTED);
                }
            } else if (strcmp(line, "UOTA INFO") == 0 || strncmp(line, "UOTA BEGIN ", 11) == 0) {
                handle_command(line, status);
            }
        } else if (used < sizeof(line) - 1 && byte >= ' ' && byte <= '~') {
            line[used++] = (char)byte;
        } else {
            // A failed transfer can leave binary data before the next command.
            used = sizeof(line);
        }
    }
}

void usb_ota_set_pcm_source(const usb_ota_pcm_source_t *source)
{
    pcm_source = source;
}

void usb_ota_set_update_guard(const usb_ota_update_guard_t *guard)
{
    update_guard = guard && guard->reserve && guard->release ? guard : NULL;
}

void usb_ota_set_ble_status(bool (*read_status)(usb_ota_ble_status_t *status))
{
    read_ble_status = read_status;
}

esp_err_t usb_ota_start(usb_ota_boot_status_t status)
{
    usb_serial_jtag_driver_config_t config = {
        .rx_buffer_size = 2 * CHUNK_SIZE,
        .tx_buffer_size = 4096,
    };
    esp_err_t result = ESP_ERR_NO_MEM;
    for (unsigned attempt = 1; attempt <= START_ATTEMPTS; ++attempt) {
        result = usb_serial_jtag_driver_install(&config);
        if (result == ESP_OK) {
            if (xTaskCreate(ota_task, "usb_ota", 4096, (void *)(uintptr_t)status, 5, NULL) == pdPASS) {
                ESP_LOGI(TAG, "USB OTA ready");
                return ESP_OK;
            }
            result = ESP_ERR_NO_MEM;
            const esp_err_t cleanup = usb_serial_jtag_driver_uninstall();
            if (cleanup != ESP_OK) {
                ESP_LOGE(TAG, "USB OTA driver cleanup failed: %s", esp_err_to_name(cleanup));
                break;
            }
        }
        if (result != ESP_ERR_NO_MEM || attempt == START_ATTEMPTS) {
            break;
        }
        ESP_LOGW(TAG, "USB OTA startup allocation failed (attempt %u); retrying", attempt);
        vTaskDelay(pdMS_TO_TICKS(START_RETRY_MS));
    }
    usb_ota_try_failed_service_rollback();
    return result;
}
