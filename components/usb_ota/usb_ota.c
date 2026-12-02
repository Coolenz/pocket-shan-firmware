#include "usb_ota.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"

enum {
    CHUNK_SIZE = 4096,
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
    size_t received = 0;
    while (received < size) {
        const int count = usb_serial_jtag_read_bytes(chunk + received, size - received,
                                                     pdMS_TO_TICKS(5000));
        if (count <= 0) {
            return ESP_ERR_TIMEOUT;
        }
        received += count;
    }
    return ESP_OK;
}

static esp_err_t receive_image(const esp_partition_t *target, size_t size,
                               const uint8_t expected_sha[SHA256_SIZE])
{
    esp_ota_handle_t ota;
    esp_err_t result = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &ota);
    if (result != ESP_OK) {
        return result;
    }

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    if (mbedtls_sha256_starts(&sha, 0) != 0) {
        result = ESP_FAIL;
        goto abort;
    }
    if (!send_reply("UOTA READY\n")) {
        result = ESP_ERR_TIMEOUT;
        goto abort;
    }

    for (size_t received = 0; received < size;) {
        const size_t remaining = size - received;
        const size_t count = remaining < CHUNK_SIZE ? remaining : CHUNK_SIZE;
        result = read_chunk(count);
        if (result != ESP_OK) {
            goto abort;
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

static void send_recording(void)
{
    if (!pcm_source) {
        send_error(ESP_ERR_NOT_SUPPORTED);
        return;
    }
    const unsigned width = pcm_source->sample_bytes;
    if (!pcm_source->sample_rate || width < 2 || width > AUDIO_MAX_SAMPLE_BYTES) {
        send_error(ESP_ERR_NOT_SUPPORTED);
        return;
    }
    const size_t total = AUDIO_SECONDS * pcm_source->sample_rate;
    esp_err_t result = pcm_source->begin(total);
    if (result != ESP_OK) {
        send_error(result);
        return;
    }

    char reply[64];
    snprintf(reply, sizeof(reply), "UOTA AUDIO %lu %u %u\n", (unsigned long)pcm_source->sample_rate,
             (unsigned)total, width);
    if (!send_reply(reply)) {
        pcm_source->end();
        return;
    }

    size_t sent = 0;
    while (sent < total) {
        const size_t remaining = total - sent;
        const size_t capacity = remaining < AUDIO_BLOCK_SAMPLES ? remaining : AUDIO_BLOCK_SAMPLES;
        const size_t count = pcm_source->read(audio_block, capacity, 1000);
        if (count == 0) {
            break;
        }
        const uint16_t header = count;
        if (count > capacity || !send_bytes(&header, sizeof(header)) || !send_bytes(audio_block, count * width)) {
            pcm_source->end();
            return;
        }
        sent += count;
    }

    result = pcm_source->end();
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

static void handle_command(const char *command)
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
        char reply[120];
        for (size_t i = 0; i < SHA256_SIZE; ++i) {
            sha[2 * i] = hex[app->app_elf_sha256[i] >> 4];
            sha[2 * i + 1] = hex[app->app_elf_sha256[i] & 0x0f];
        }
        sha[sizeof(sha) - 1] = '\0';
        snprintf(reply, sizeof(reply), "UOTA INFO 1 %s %lu %s\n",
                 esp_ota_get_running_partition()->label, (unsigned long)target->size, sha);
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

    const esp_err_t result = receive_image(target, size, expected_sha);
    if (result != ESP_OK) {
        send_error(result);
        return;
    }
    send_reply("UOTA DONE\n");
    usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(1000));
    esp_restart();
}

static void ota_task(void *arg)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
    }

    char line[100];
    size_t used = 0;
    for (;;) {
        char byte;
        if (usb_serial_jtag_read_bytes(&byte, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (byte == '\n') {
            if (used < sizeof(line)) {
                line[used] = '\0';
                if (strcmp(line, "UOTA RECORD") == 0) {
                    send_recording();
                } else if (strcmp(line, "UOTA INFO") == 0 || strncmp(line, "UOTA BEGIN ", 11) == 0) {
                    handle_command(line);
                }
            }
            used = 0;
        } else if (used < sizeof(line)) {
            line[used++] = byte;
        }
    }
}

void usb_ota_set_pcm_source(const usb_ota_pcm_source_t *source)
{
    pcm_source = source;
}

esp_err_t usb_ota_start(void)
{
    usb_serial_jtag_driver_config_t config = {
        .rx_buffer_size = 2 * CHUNK_SIZE,
        .tx_buffer_size = 4096,
    };
    const esp_err_t result = usb_serial_jtag_driver_install(&config);
    if (result != ESP_OK) {
        return result;
    }
    if (xTaskCreate(ota_task, "usb_ota", 4096, NULL, 5, NULL) != pdPASS) {
        usb_serial_jtag_driver_uninstall();
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "USB OTA ready");
    return ESP_OK;
}
