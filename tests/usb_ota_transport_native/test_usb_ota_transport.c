#include <assert.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "bootloader_common.h"
#include "driver/usb_serial_jtag.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "startup.h"

#define TEST_HASH "0000000000000000000000000000000000000000000000000000000000000000"
#define BEGIN_SMALL "UOTA BEGIN 304 " TEST_HASH "\n"
#define BEGIN_LARGE "UOTA BEGIN 4100 " TEST_HASH "\n"
#define BEGIN_SHORT "UOTA BEGIN 4 " TEST_HASH "\n"

enum { SMALL_IMAGE_BYTES = 304, LARGE_IMAGE_BYTES = 4100, FIRST_BLOCK_BYTES = 4096, CHIP_REVISION = 102 };

_Static_assert(offsetof(esp_image_header_t, min_chip_rev_full) == 15 &&
               offsetof(esp_image_header_t, max_chip_rev_full) == 17, "ESP-IDF revision field offsets");

static const esp_partition_t running = { .label = "ota_0", .address = 0x10000, .size = 0x7f0000 };
static const esp_partition_t target = { .label = "ota_1", .address = 0x800000, .size = 0x200000 };
static const esp_partition_t legacy_target = { .label = "ota_1", .address = 0x800000, .size = 0x7f0000 };
static const esp_partition_t audio = { .label = "audio", .address = 0xa00000, .size = 0x600000 };
static TaskFunction_t run_task;
static void *task_argument;
static jmp_buf pause_task;

static struct {
    bool installed;
    unsigned driver_failures, task_failures;
    esp_err_t driver_error, uninstall_error;
    unsigned install_calls, uninstall_calls, task_attempts, delays, rollback_calls;
} startup;

static struct {
    const uint8_t *input;
    size_t remaining, binary_received, image_written;
    char output[256];
    size_t logged;
    unsigned reserve_calls, release_calls, begin_calls, abort_calls, write_calls, boot_calls;
    unsigned partition_reads, next_target_lookups, chip_validation_calls;
    bool recording, reserved, restarted, recovery, fail_boot_selection;
    bool legacy_layout, target_missing, fragment_reads, corrupt_digest, ignore_max_revision;
} serial;

static struct {
    bool busy, reserved, fail_header;
    unsigned reservations, begins, reads, ends, releases;
    esp_err_t start_error;
} pcm;

esp_err_t usb_serial_jtag_driver_install(usb_serial_jtag_driver_config_t *config)
{
    assert(!startup.installed && config->rx_buffer_size == 8192 && config->tx_buffer_size == 4096);
    if (++startup.install_calls <= startup.driver_failures) {
        return startup.driver_error;
    }
    startup.installed = true;
    return ESP_OK;
}

esp_err_t usb_serial_jtag_driver_uninstall(void)
{
    assert(startup.installed && !run_task);
    ++startup.uninstall_calls;
    if (startup.uninstall_error == ESP_OK) {
        startup.installed = false;
    }
    return startup.uninstall_error;
}

int usb_serial_jtag_read_bytes(void *buffer, size_t length, TickType_t wait)
{
    if (serial.remaining == 0 && wait == portMAX_DELAY) {
        longjmp(pause_task, 1);
    }
    size_t count = serial.remaining < length ? serial.remaining : length;
    if (serial.fragment_reads && count > 17) {
        count = 17;
    }
    memcpy(buffer, serial.input, count);
    serial.input += count;
    serial.remaining -= count;
    if (wait != portMAX_DELAY) {
        serial.binary_received += count;
    }
    return (int)count;
}

int usb_serial_jtag_write_bytes(const void *buffer, size_t length, TickType_t wait)
{
    assert(wait == pdMS_TO_TICKS(1000) && serial.logged + length < sizeof(serial.output));
    if (pcm.fail_header && length >= 11 && memcmp(buffer, "UOTA AUDIO ", 11) == 0) {
        return -1;
    }
    memcpy(serial.output + serial.logged, buffer, length);
    serial.logged += length;
    return (int)length;
}

esp_err_t usb_serial_jtag_wait_tx_done(TickType_t wait)
{
    assert(wait == pdMS_TO_TICKS(1000) && (serial.recovery || serial.reserved));
    return ESP_OK;
}

int xTaskCreate(TaskFunction_t task, const char *name, unsigned stack, void *argument, unsigned priority, void *handle)
{
    assert(startup.installed && !run_task && strcmp(name, "usb_ota") == 0 && stack == 4096 && priority == 5 && !handle);
    if (++startup.task_attempts <= startup.task_failures) {
        return 0;
    }
    run_task = task;
    task_argument = argument;
    return pdPASS;
}

void vTaskDelay(TickType_t ticks)
{
    assert(!startup.installed && !run_task && !startup.rollback_calls && ticks == pdMS_TO_TICKS(100));
    ++startup.delays;
}

void vTaskSetTimeOutState(TimeOut_t *state) { *state = 0; }
int xTaskCheckForTimeOut(TimeOut_t *state, TickType_t *remaining) { return *state || !*remaining; }

const esp_app_desc_t *esp_app_get_description(void)
{
    static const esp_app_desc_t app;
    return &app;
}

const esp_partition_t *esp_ota_get_running_partition(void) { return &running; }

const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *start)
{
    assert(!start);
    ++serial.next_target_lookups;
    return serial.target_missing ? NULL : &target;
}

const esp_partition_t *esp_partition_find_first(esp_partition_type_t type, esp_partition_subtype_t subtype,
                                                const char *label)
{
    ++serial.partition_reads;
    if (subtype == ESP_PARTITION_SUBTYPE_DATA_SPIFFS) {
        assert(type == ESP_PARTITION_TYPE_DATA && label && strcmp(label, audio.label) == 0);
        return serial.legacy_layout ? NULL : &audio;
    }
    assert(type == ESP_PARTITION_TYPE_APP && !label);
    if (subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0) {
        return &running;
    }
    assert(subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1);
    if (serial.target_missing) {
        return NULL;
    }
    return serial.legacy_layout ? &legacy_target : &target;
}

esp_err_t esp_ota_begin(const esp_partition_t *partition, size_t image_size, esp_ota_handle_t *handle)
{
    assert(partition == &target && image_size == OTA_WITH_SEQUENTIAL_WRITES);
    assert(serial.recovery || serial.reserved);
    assert(serial.binary_received == SMALL_IMAGE_BYTES || serial.binary_received == FIRST_BLOCK_BYTES);
    assert(serial.image_written == 0 && strstr(serial.output, "UOTA READY\n"));
    assert(serial.chip_validation_calls == 1);
    ++serial.begin_calls;
    *handle = 1;
    return ESP_OK;
}

esp_err_t bootloader_common_check_chip_validity(const esp_image_header_t *header, esp_image_type type)
{
    assert(header && type == ESP_IMAGE_APPLICATION && !serial.begin_calls && !serial.write_calls);
    ++serial.chip_validation_calls;
    const uint16_t maximum = header->max_chip_rev_full;
    if (header->chip_id != ESP_CHIP_ID_ESP32S3 || CHIP_REVISION < header->min_chip_rev_full ||
        (maximum != 0 && maximum != UINT16_MAX && CHIP_REVISION > maximum && !serial.ignore_max_revision)) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t esp_ota_write(esp_ota_handle_t handle, const void *data, size_t size)
{
    assert(handle == 1 && data);
    if (serial.image_written == 0) {
        assert((size == SMALL_IMAGE_BYTES || size == FIRST_BLOCK_BYTES) &&
               ((const uint8_t *)data)[0] == ESP_IMAGE_HEADER_MAGIC);
    } else {
        assert(serial.image_written == FIRST_BLOCK_BYTES && size == LARGE_IMAGE_BYTES - FIRST_BLOCK_BYTES);
    }
    serial.image_written += size;
    assert(serial.recovery || serial.reserved);
    ++serial.write_calls;
    return ESP_OK;
}

esp_err_t esp_ota_end(esp_ota_handle_t handle)
{
    assert(handle == 1 && (serial.recovery || serial.reserved));
    return ESP_OK;
}

esp_err_t esp_ota_abort(esp_ota_handle_t handle)
{
    assert(handle == 1 && (serial.recovery || serial.reserved));
    ++serial.abort_calls;
    return ESP_OK;
}

esp_err_t esp_ota_set_boot_partition(const esp_partition_t *partition)
{
    assert(partition == &target && (serial.recovery || serial.reserved));
    ++serial.boot_calls;
    return serial.fail_boot_selection ? ESP_FAIL : ESP_OK;
}

_Noreturn void esp_restart(void)
{
    assert(serial.recovery || serial.reserved);
    serial.restarted = true;
    longjmp(pause_task, 1);
}

usb_ota_boot_status_t usb_ota_prepare_boot(usb_ota_boot_status_t status) { return status; }
void usb_ota_try_failed_service_rollback(void)
{
    assert(!run_task);
    ++startup.rollback_calls;
}

void mbedtls_sha256_init(mbedtls_sha256_context *context) { *context = 0; }
void mbedtls_sha256_free(mbedtls_sha256_context *context) { assert(*context >= 0); }
int mbedtls_sha256_starts(mbedtls_sha256_context *context, int is224) { return *context || is224; }

int mbedtls_sha256_update(mbedtls_sha256_context *context, const uint8_t *data, size_t length)
{
    assert(data && length);
    *context += (int)length;
    return 0;
}

int mbedtls_sha256_finish(mbedtls_sha256_context *context, uint8_t *output)
{
    assert(*context == SMALL_IMAGE_BYTES || *context == LARGE_IMAGE_BYTES);
    memset(output, 0, 32);
    output[0] = serial.corrupt_digest ? 1 : 0;
    return 0;
}

void test_usb_log(const char *tag, const char *message, ...)
{
    assert(tag && message);
}

const char *esp_err_to_name(esp_err_t error)
{
    switch (error) {
    case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
    case ESP_ERR_NOT_SUPPORTED: return "ESP_ERR_NOT_SUPPORTED";
    case ESP_ERR_TIMEOUT: return "ESP_ERR_TIMEOUT";
    case ESP_ERR_INVALID_CRC: return "ESP_ERR_INVALID_CRC";
    case ESP_ERR_OTA_VALIDATE_FAILED: return "ESP_ERR_OTA_VALIDATE_FAILED";
    case ESP_FAIL: return "ESP_FAIL";
    default: assert(0 && "Unexpected test error code"); return "unexpected";
    }
}

static bool reserve(void)
{
    assert(!serial.reserved);
    ++serial.reserve_calls;
    serial.reserved = !serial.recording;
    return serial.reserved;
}

static void release(void)
{
    assert(serial.reserved);
    ++serial.release_calls;
    serial.reserved = false;
}

static void reset_startup(void)
{
    memset(&startup, 0, sizeof(startup));
    run_task = NULL;
    task_argument = NULL;
}

static void drive_bytes(const char *command, const uint8_t *bytes, size_t length)
{
    uint8_t input[LARGE_IMAGE_BYTES + 256];
    const size_t command_length = strlen(command);
    assert(command_length + length <= sizeof(input));
    memcpy(input, command, command_length);
    if (length) {
        memcpy(input + command_length, bytes, length);
    }
    serial.input = input;
    serial.remaining = command_length + length;
    serial.binary_received = 0;
    serial.image_written = 0;
    reset_startup();
    assert(usb_ota_start(serial.recovery ? USB_OTA_BOOT_APP_FAILED : USB_OTA_BOOT_READY) == ESP_OK && run_task);
    if (setjmp(pause_task) == 0) {
        run_task(task_argument);
        assert(0 && "OTA task runs until interrupted or rebooted");
    }
}

static void check_startup_retries(void)
{
    reset_startup();
    startup.driver_failures = 1;
    startup.driver_error = ESP_ERR_NO_MEM;
    assert(usb_ota_start(USB_OTA_BOOT_READY) == ESP_OK);
    assert(startup.installed && run_task && (uintptr_t)task_argument == USB_OTA_BOOT_READY);
    assert(startup.install_calls == 2 && startup.task_attempts == 1 && !startup.uninstall_calls);
    assert(startup.delays == 1 && !startup.rollback_calls);

    reset_startup();
    startup.task_failures = 1;
    assert(usb_ota_start(USB_OTA_BOOT_APP_FAILED) == ESP_OK);
    assert(startup.installed && run_task && (uintptr_t)task_argument == USB_OTA_BOOT_APP_FAILED);
    assert(startup.install_calls == 2 && startup.task_attempts == 2 && startup.uninstall_calls == 1);
    assert(startup.delays == 1 && !startup.rollback_calls);

    reset_startup();
    startup.driver_failures = 4;
    startup.driver_error = ESP_ERR_NO_MEM;
    assert(usb_ota_start(USB_OTA_BOOT_READY) == ESP_ERR_NO_MEM);
    assert(startup.install_calls == 3 && !startup.task_attempts && !startup.uninstall_calls);
    assert(startup.delays == 2 && startup.rollback_calls == 1 && !startup.installed);

    reset_startup();
    startup.task_failures = 4;
    assert(usb_ota_start(USB_OTA_BOOT_READY) == ESP_ERR_NO_MEM);
    assert(startup.install_calls == 3 && startup.task_attempts == 3 && startup.uninstall_calls == 3);
    assert(startup.delays == 2 && startup.rollback_calls == 1 && !startup.installed);

    reset_startup();
    startup.driver_failures = 1;
    startup.driver_error = ESP_ERR_INVALID_STATE;
    assert(usb_ota_start(USB_OTA_BOOT_READY) == ESP_ERR_INVALID_STATE);
    assert(startup.install_calls == 1 && !startup.task_attempts && !startup.uninstall_calls);
    assert(!startup.delays && startup.rollback_calls == 1);

    reset_startup();
    startup.task_failures = 1;
    startup.uninstall_error = ESP_FAIL;
    assert(usb_ota_start(USB_OTA_BOOT_READY) == ESP_ERR_NO_MEM);
    assert(startup.install_calls == 1 && startup.task_attempts == 1 && startup.uninstall_calls == 1);
    assert(!startup.delays && startup.rollback_calls == 1 && startup.installed);
}

static void drive(const char *command)
{
    drive_bytes(command, NULL, 0);
}

static void make_image(uint8_t *data, size_t length)
{
    const esp_image_header_t header = {
        .magic = ESP_IMAGE_HEADER_MAGIC, .segment_count = 1, .chip_id = ESP_CHIP_ID_ESP32S3,
    };
    const esp_image_segment_header_t segment = { .data_len = (length & ~(size_t)15) - 16 - sizeof(header) - sizeof(segment) };
    const esp_app_desc_t descriptor = { .magic_word = ESP_APP_DESC_MAGIC_WORD };
    assert(length >= sizeof(header) + sizeof(segment) + sizeof(descriptor));
    memset(data, 0xa5, length);
    memcpy(data, &header, sizeof(header));
    memcpy(data + sizeof(header), &segment, sizeof(segment));
    memcpy(data + sizeof(header) + sizeof(segment), &descriptor, sizeof(descriptor));
}

static void check_layout(bool recovery, bool legacy, bool target_missing, const char *reply)
{
    memset(&serial, 0, sizeof(serial));
    serial.recording = true;
    serial.recovery = recovery;
    serial.legacy_layout = legacy;
    serial.target_missing = target_missing;
    drive("UOTA LAYOUT unwanted\nUOTA LAYOUT\n");
    assert(strcmp(serial.output, reply) == 0);
    assert(serial.partition_reads == 3 && !serial.next_target_lookups);
    assert(!serial.reserve_calls && !serial.release_calls && !serial.restarted);
    assert(!serial.begin_calls && !serial.write_calls && !serial.abort_calls && !serial.boot_calls);
}

static void check_backup_preserved(const char *command, const uint8_t *data, size_t length, const char *reply)
{
    memset(&serial, 0, sizeof(serial));
    serial.fragment_reads = true;
    drive_bytes(command, data, length);
    assert(strcmp(serial.output, reply) == 0);
    assert(serial.reserve_calls == 1 && serial.release_calls == 1 && !serial.reserved);
    assert(!serial.begin_calls && !serial.write_calls && !serial.abort_calls && !serial.boot_calls && !serial.restarted);
}

static void check_chip_revision_preflight(void)
{
    static const struct {
        uint16_t minimum, maximum;
        bool ignore_maximum, recovery, accepted;
    } cases[] = {
        { CHIP_REVISION + 1, 0, false, false, false },
        { 0, CHIP_REVISION - 1, false, false, false },
        { CHIP_REVISION + 1, 0, true, true, false },
        { CHIP_REVISION, CHIP_REVISION, false, false, true },
        { 0, UINT16_MAX, false, false, true },
        { 0, CHIP_REVISION - 1, true, false, true },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint8_t image[SMALL_IMAGE_BYTES];
        make_image(image, sizeof(image));
        esp_image_header_t header;
        memcpy(&header, image, sizeof(header));
        header.min_chip_rev_full = cases[i].minimum;
        header.max_chip_rev_full = cases[i].maximum;
        memcpy(image, &header, sizeof(header));

        memset(&serial, 0, sizeof(serial));
        serial.ignore_max_revision = cases[i].ignore_maximum;
        serial.recovery = cases[i].recovery;
        drive_bytes(BEGIN_SMALL, image, sizeof(image));
        assert(serial.chip_validation_calls == 1);
        assert(serial.reserve_calls == 1);
        if (cases[i].accepted) {
            assert(strcmp(serial.output, "UOTA READY\nUOTA DONE\n") == 0);
            assert(serial.begin_calls == 1 && serial.write_calls == 1 && serial.boot_calls == 1 && serial.restarted);
            assert(!serial.release_calls);
        } else {
            assert(strcmp(serial.output, "UOTA READY\nUOTA ERROR ESP_ERR_OTA_VALIDATE_FAILED\n") == 0);
            assert(!serial.begin_calls && !serial.write_calls && !serial.abort_calls && !serial.boot_calls);
            assert(!serial.restarted && serial.release_calls == serial.reserve_calls && !serial.reserved);
        }
    }
}

static void check_invalid_prefixes(void)
{
    const char invalid[] = "UOTA READY\nUOTA ERROR ESP_ERR_OTA_VALIDATE_FAILED\n";
    const char timeout[] = "UOTA READY\nUOTA ERROR ESP_ERR_TIMEOUT\n";
    uint8_t image[LARGE_IMAGE_BYTES];
    uint8_t small[SMALL_IMAGE_BYTES];
    make_image(image, sizeof(image));
    check_backup_preserved(BEGIN_SMALL, NULL, 0, timeout);
    check_backup_preserved(BEGIN_LARGE, image, SMALL_IMAGE_BYTES, timeout);
    check_backup_preserved(BEGIN_SHORT, image, 4, invalid);
    image[offsetof(esp_image_header_t, magic)] = 0;
    check_backup_preserved(BEGIN_LARGE, image, FIRST_BLOCK_BYTES, invalid);

    const size_t descriptor_offset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    const size_t invalid_offsets[] = {
        offsetof(esp_image_header_t, magic), offsetof(esp_image_header_t, chip_id),
        offsetof(esp_image_header_t, segment_count), descriptor_offset,
    };
    for (size_t i = 0; i < sizeof(invalid_offsets) / sizeof(invalid_offsets[0]); ++i) {
        make_image(small, sizeof(small));
        small[invalid_offsets[i]] = 0;
        check_backup_preserved(BEGIN_SMALL, small, sizeof(small), invalid);
    }
    const uint32_t invalid_segment_sizes[] = {
        sizeof(esp_app_desc_t) - 1, sizeof(esp_app_desc_t) + 1, sizeof(esp_app_desc_t) + 16, SMALL_IMAGE_BYTES,
    };
    for (size_t i = 0; i < sizeof(invalid_segment_sizes) / sizeof(invalid_segment_sizes[0]); ++i) {
        make_image(small, sizeof(small));
        const size_t length_offset = sizeof(esp_image_header_t) + offsetof(esp_image_segment_header_t, data_len);
        memcpy(small + length_offset, &invalid_segment_sizes[i], sizeof(invalid_segment_sizes[i]));
        check_backup_preserved(BEGIN_SMALL, small, sizeof(small), invalid);
    }
    for (uint8_t hash_appended = 1; hash_appended <= 2; ++hash_appended) {
        make_image(small, sizeof(small));
        small[offsetof(esp_image_header_t, hash_appended)] = hash_appended;
        check_backup_preserved(BEGIN_SMALL, small, sizeof(small), invalid);
    }
    make_image(small, sizeof(small));
    small[offsetof(esp_image_header_t, segment_count)] = 3;
    check_backup_preserved(BEGIN_SMALL, small, sizeof(small), invalid);
}

static bool read_ble_status(usb_ota_ble_status_t *status)
{
    assert(!serial.recovery);
    *status = (usb_ota_ble_status_t){
        .address = {0xaa, 0xbb, 0xcc, 0x0d, 0xee, 0xff}, .synced = true, .advertising = true,
        .interval_ms = 100, .starts = UINT32_MAX, .last_error = -7,
    };
    return true;
}

static bool ble_unavailable(usb_ota_ble_status_t *status)
{
    (void)status;
    return false;
}

static void check_ble_status(void)
{
    memset(&serial, 0, sizeof(serial));
    serial.target_missing = serial.recording = true;
    usb_ota_set_ble_status(read_ble_status);
    drive("UOTA BLE unwanted\nUOTA BLE\n");
    assert(strcmp(serial.output, "UOTA BLE 1 AA:BB:CC:0D:EE:FF 1 1 0 100 4294967295 -7\n") == 0);
    assert(!serial.next_target_lookups && !serial.partition_reads && !serial.reserve_calls && !serial.begin_calls);

    memset(&serial, 0, sizeof(serial));
    serial.recovery = true;
    drive("UOTA BLE\n");
    serial.recovery = false;
    usb_ota_set_ble_status(ble_unavailable);
    drive("UOTA BLE\n");
    usb_ota_set_ble_status(NULL);
    drive("UOTA BLE\n");
    assert(strcmp(serial.output, "UOTA ERROR ESP_ERR_NOT_SUPPORTED\n"
                  "UOTA ERROR ESP_ERR_NOT_SUPPORTED\nUOTA ERROR ESP_ERR_NOT_SUPPORTED\n") == 0);
}

static bool reserve_pcm(void)
{
    assert(!pcm.reserved);
    ++pcm.reservations;
    pcm.reserved = !pcm.busy;
    return pcm.reserved;
}

static void release_pcm(void)
{
    assert(pcm.reserved);
    pcm.reserved = false;
    ++pcm.releases;
}

static esp_err_t begin_pcm(size_t count)
{
    assert(pcm.reserved && count == 20);
    ++pcm.begins;
    return pcm.start_error;
}

static size_t read_pcm(uint8_t *samples, size_t capacity, uint32_t wait)
{
    assert(pcm.reserved && capacity == 20 && wait == 1000);
    ++pcm.reads;
    memset(samples, 0x25, capacity * 3);
    return capacity;
}

static esp_err_t end_pcm(void)
{
    assert(pcm.reserved);
    ++pcm.ends;
    return ESP_OK;
}

static void check_pcm_reservation(void)
{
    static const usb_ota_pcm_source_t source = {
        .sample_rate = 2, .sample_bytes = 3, .begin = begin_pcm, .read = read_pcm,
        .end = end_pcm, .reserve = reserve_pcm, .release = release_pcm,
    };
    usb_ota_set_pcm_source(&source);

    memset(&serial, 0, sizeof(serial));
    pcm.busy = true;
    drive("UOTA RECORD\n");
    assert(strcmp(serial.output, "UOTA ERROR MIC_BUSY\n") == 0);
    assert(pcm.reservations == 1 && !pcm.begins && !pcm.releases);

    memset(&serial, 0, sizeof(serial));
    pcm.busy = false;
    pcm.start_error = ESP_FAIL;
    drive("UOTA RECORD\n");
    assert(strcmp(serial.output, "UOTA ERROR ESP_FAIL\n") == 0);
    assert(pcm.begins == 1 && !pcm.ends && pcm.releases == 1 && !pcm.reserved);

    memset(&serial, 0, sizeof(serial));
    pcm.start_error = ESP_OK;
    pcm.fail_header = true;
    drive("UOTA RECORD\n");
    assert(!serial.logged && pcm.begins == 2 && !pcm.reads && pcm.ends == 1 && pcm.releases == 2);
    assert(!pcm.reserved);

    memset(&serial, 0, sizeof(serial));
    pcm.fail_header = false;
    drive("UOTA RECORD\n");
    const char response_header[] = "UOTA AUDIO 2 20 3\n";
    const char response_end[] = "UOTA AUDIO END\n";
    assert(memcmp(serial.output, response_header, sizeof(response_header) - 1) == 0);
    assert(memcmp(serial.output + serial.logged - (sizeof(response_end) - 1), response_end, sizeof(response_end) - 1) == 0);
    assert(pcm.begins == 3 && pcm.reads == 1 && pcm.ends == 2 && pcm.releases == 3 && !pcm.reserved);

    memset(&serial, 0, sizeof(serial));
    serial.recovery = true;
    drive("UOTA RECORD\n");
    assert(strcmp(serial.output, "UOTA ERROR ESP_ERR_NOT_SUPPORTED\n") == 0);
    assert(pcm.reservations == 4);
    usb_ota_set_pcm_source(NULL);
}

int main(void)
{
    static const usb_ota_update_guard_t guard = { reserve, release };
    usb_ota_set_update_guard(&guard);
    check_startup_retries();
    puts("USB OTA startup passed: transient failures retry after cleanup; terminal failures retain rollback and errors");

    serial.recording = true;
    drive("UOTA INFO\nUOTA BEGIN 0 " TEST_HASH "\n" BEGIN_SMALL);
    assert(strcmp(serial.output, "UOTA INFO 1 ota_0 2097152 " TEST_HASH "\n"
                  "UOTA ERROR ESP_ERR_INVALID_ARG\nUOTA ERROR RECORDING\n") == 0);
    assert(serial.reserve_calls == 1 && !serial.begin_calls && !serial.release_calls && !serial.restarted);

    check_invalid_prefixes();
    check_chip_revision_preflight();
    uint8_t small[SMALL_IMAGE_BYTES], large[LARGE_IMAGE_BYTES];
    make_image(small, sizeof(small));
    make_image(large, sizeof(large));

    memset(&serial, 0, sizeof(serial));
    serial.fragment_reads = true;
    drive_bytes(BEGIN_LARGE, large, FIRST_BLOCK_BYTES);
    assert(strcmp(serial.output, "UOTA READY\nUOTA NEXT\nUOTA ERROR ESP_ERR_TIMEOUT\n") == 0);
    assert(serial.reserve_calls == 1 && serial.begin_calls == 1 && serial.abort_calls == 1);
    assert(serial.release_calls == 1 && serial.write_calls == 1 && !serial.boot_calls);
    assert(!serial.reserved && !serial.restarted);

    memset(&serial, 0, sizeof(serial));
    serial.corrupt_digest = true;
    drive_bytes(BEGIN_SMALL, small, sizeof(small));
    assert(strcmp(serial.output, "UOTA READY\nUOTA ERROR ESP_ERR_INVALID_CRC\n") == 0);
    assert(serial.begin_calls == 1 && serial.write_calls == 1 && serial.abort_calls == 1 && !serial.boot_calls);
    assert(serial.release_calls == 1 && !serial.reserved && !serial.restarted);

    memset(&serial, 0, sizeof(serial));
    serial.fail_boot_selection = true;
    drive_bytes(BEGIN_SMALL, small, sizeof(small));
    assert(strstr(serial.output, "UOTA READY\nUOTA ERROR ESP_FAIL\n") != NULL);
    assert(serial.reserve_calls == 1 && serial.boot_calls == 1 && serial.release_calls == 1 && !serial.reserved);

    memset(&serial, 0, sizeof(serial));
    serial.fail_boot_selection = false;
    drive_bytes(BEGIN_LARGE, large, sizeof(large));
    assert(strcmp(serial.output, "UOTA READY\nUOTA NEXT\nUOTA DONE\n") == 0);
    assert(serial.reserve_calls == 1 && serial.boot_calls == 1 && serial.release_calls == 0);
    assert(serial.restarted && serial.reserved && serial.write_calls == 2);

    memset(&serial, 0, sizeof(serial));
    serial.recovery = serial.recording = true;
    drive("UOTA INFO\n" BEGIN_SMALL);
    assert(strcmp(serial.output, "UOTA INFO 1 ota_0 2097152 " TEST_HASH " RECOVERY_APP\n"
                  "UOTA ERROR RECORDING\n") == 0);
    assert(serial.reserve_calls == 1 && !serial.begin_calls && !serial.release_calls && !serial.restarted);

    memset(&serial, 0, sizeof(serial));
    serial.recovery = true;
    drive_bytes(BEGIN_SMALL, small, sizeof(small));
    assert(strcmp(serial.output, "UOTA READY\nUOTA DONE\n") == 0);
    assert(serial.reserve_calls == 1 && !serial.release_calls && serial.restarted && serial.boot_calls == 1);

    memset(&serial, 0, sizeof(serial));
    serial.recovery = true;
    usb_ota_set_update_guard(NULL);
    drive_bytes(BEGIN_SMALL, small, sizeof(small));
    assert(strcmp(serial.output, "UOTA READY\nUOTA DONE\n") == 0);
    assert(!serial.reserve_calls && !serial.release_calls && serial.restarted && serial.boot_calls == 1);
    puts("USB OTA guard passed: block before flash, release on errors, protect live-app recovery, repair without an app");
    puts("USB OTA preflight passed: missing, partial and malformed first blocks preserve the backup; valid blocks stream");
    puts("USB OTA chip revision passed: application bounds and SDK maximum override checked before touching the backup");

    check_layout(false, false, false, "UOTA LAYOUT 1 65536 8323072 8388608 2097152 10485760 6291456\n");
    check_layout(false, true, false, "UOTA LAYOUT 1 65536 8323072 8388608 8323072 0 0\n");
    check_layout(true, false, true, "UOTA LAYOUT 1 65536 8323072 0 0 10485760 6291456\n");
    puts("USB OTA layout passed: current and legacy maps, read-only during recording and recovery without OTA target");
    check_ble_status();
    puts("USB BLE status passed: read-only snapshot, recovery and missing source");
    check_pcm_reservation();
    puts("USB recording passed: microphone busy, start and transport failures, recovery, and reservation release");
    return 0;
}
