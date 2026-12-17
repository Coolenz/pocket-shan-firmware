#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_store.h"
#include "bsp_audio.h"
#include "esp_opus_enc.h"
#include "esp_partition.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "ogg_muxer.h"

enum {
    FRAME_MS = 20, FRAME_SAMPLES = 960, LONG_SECONDS = 60, LONG_FRAMES = 3000, SHORT_FRAMES = 9,
    NEARLY_FULL_FRAMES = LONG_FRAMES - 3,
    PAGE_HEADER = 27, PACKETS_PER_PAGE = 50, OPUS_BYTES = 3, REPLAY_CHUNK = 129,
};

static const uint8_t opus_silence[OPUS_BYTES] = {0xf8, 0xff, 0xfe};
static const uint8_t recording_color[] = {0x00, 0xff, 0x75};
enum { FLASH_BYTES = 6 * 1024 * 1024, FLASH_SECTOR = 4096, STAMP_OFFSET = 252 };
static const esp_partition_t audio_partition = { .address = 0xa00000, .size = FLASH_BYTES, .erase_size = FLASH_SECTOR };
static const esp_partition_t moved_partition = { .address = 0x900000, .size = FLASH_BYTES, .erase_size = FLASH_SECTOR };
typedef enum {
    FORMAT_NONE, FORMAT_BLANK, FORMAT_PREFIX, FORMAT_TORN_MAGIC, FORMAT_TORN_COUNT,
    FORMAT_FOREIGN_DATA, FORMAT_BAD_MAGIC, FORMAT_NON_PREFIX, FORMAT_READ_ERROR, FORMAT_MOVED, FORMAT_MOUNTED,
} format_case_t;
static format_case_t format_case;
static unsigned mount_calls, format_calls, flash_reads;
static TaskFunction_t pending_task;
static unsigned capture_frames, frames_before_stop, timeout_frame, encoder_fail_frame;
static TickType_t capture_ticks;
static size_t remaining_capture_samples;
static bool capture_open, fail_muxer_close;
static esp_err_t capture_begin_error, capture_end_error;
static esp_audio_err_t encoder_open_error;
unsigned host_actions[HOST_ACTION_COUNT];
unsigned host_color_rename_failures;
unsigned host_marker_write_failures;
bool host_assert_read_only;
bool host_fail_receipt_open;
bool host_fail_receipt_rename;
bool host_fail_catalog_list;
const char *const *host_catalog_order;
static const char *mutation_probe_path;
static unsigned mutation_probes;
static uint32_t persisted_deleted_id;
static uint8_t streamed_clip[16384];
static size_t live_bytes;
static uint32_t live_id;
static bool streamed_while_capturing;

static void capture_live(uint32_t id, uint32_t offset, const uint8_t *data, size_t length)
{
    assert(audio_store_status().recording && data && length);
    if (!offset) {
        live_id = id;
        live_bytes = 0;
        streamed_while_capturing = false;
    }
    assert(id == live_id && offset == live_bytes && live_bytes + length <= sizeof(streamed_clip));
    memcpy(streamed_clip + live_bytes, data, length);
    live_bytes += length;
    if (capture_open && capture_frames && remaining_capture_samples) {
        streamed_while_capturing = true;
    }
}

typedef enum {
    RETRY_UNOBSERVED, RETRY_COLOR, RETRY_MARKER, RETRY_PERSISTENT, RETRY_COLLISION, RETRY_DAMAGED_STAGE,
} publication_retry_case_t;
static publication_retry_case_t publication_retry_case;
static unsigned publication_delays;
static uint8_t staged_bytes[1024], previous_digest[AUDIO_STORE_SHA256_BYTES];
static size_t staged_size;
static uint32_t previous_size;
static const uint8_t occupied_id_contents[] = {0x41, 0x19, 0x5e, 0x00};

SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *mutex)
{
    *mutex = false;
    return mutex;
}

bool xSemaphoreTake(SemaphoreHandle_t mutex, uint32_t timeout)
{
    assert(timeout == portMAX_DELAY || timeout == 0);
    if (*mutex) {
        assert(timeout == 0);
        return false;
    }
    *mutex = true;
    return true;
}

void xSemaphoreGive(SemaphoreHandle_t mutex)
{
    assert(*mutex);
    *mutex = false;
}

int xTaskCreate(TaskFunction_t task, const char *name, unsigned stack_size, void *arg, int priority, void *handle)
{
    assert(!pending_task && arg == NULL && handle == NULL);
    if (strcmp(name, "audio_mount") == 0) {
        assert(!audio_store_reserve_update());
        assert(!audio_store_reserve_usb_capture());
    } else if (strcmp(name, "audio_record") == 0) {
        // The request reserves the recorder before scheduling any actual capture.
        assert(!audio_store_reserve_update());
        assert(!audio_store_reserve_usb_capture());
        const audio_store_status_t status = audio_store_status();
        assert(status.recording && !status.capturing && !status.stopping);
    } else if (strcmp(name, "audio_reclaim") == 0) {
        assert(!audio_store_reserve_update() && !audio_store_status().recording);
        assert(!audio_store_reserve_usb_capture());
    }
    pending_task = task;
    return pdPASS;
}

void host_probe_clip_mutation(const char *path)
{
    if (mutation_probe_path) {
        assert(strcmp(mutation_probe_path, path) == 0);
        ++mutation_probes;
        assert(!audio_store_reserve_update());
        assert(!audio_store_reserve_usb_capture());
    }
}

void vTaskDelete(void *task)
{
    assert(task == NULL);
}

static void finish_task(void)
{
    assert(pending_task);
    TaskFunction_t task = pending_task;
    pending_task = NULL;
    task(NULL);
    assert(!pending_task);
}

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    assert(type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_DATA_SPIFFS);
    assert(strcmp(label, "audio") == 0);
    return format_case == FORMAT_MOVED ? &moved_partition : &audio_partition;
}

esp_err_t esp_partition_read(const esp_partition_t *partition, size_t offset, void *data, size_t size)
{
    assert((partition == &audio_partition || partition == &moved_partition) && offset + size <= partition->size);
    assert(format_case != FORMAT_NONE && format_case != FORMAT_MOUNTED);
    ++flash_reads;
    if (format_case == FORMAT_READ_ERROR && offset == FLASH_BYTES - FLASH_SECTOR) {
        return ESP_FAIL;
    }
    memset(data, 0xff, size);
    uint8_t *bytes = data;
    // Exact footer bytes for the first three sectors of the shipped empty image, from ESP-IDF SPIFFS.
    static const uint8_t first_stamp[] = {0x29, 0x02, 0x00, 0x00};
    static const uint8_t second_stamp[] = {0xd6, 0x01, 0x00, 0x00};
    static const uint8_t third_stamp[] = {0xd7, 0x01, 0x00, 0x00};
    if (format_case == FORMAT_BLANK) {
        return ESP_OK;
    }
    if (offset == 0 && format_case == FORMAT_TORN_COUNT) {
        bytes[STAMP_OFFSET + 2] = 0xfe;
    } else if (offset == 0) {
        memcpy(bytes + STAMP_OFFSET, first_stamp, sizeof(first_stamp));
        if (format_case == FORMAT_BAD_MAGIC) {
            bytes[STAMP_OFFSET] &= 0xfe;
        }
    } else if (offset == FLASH_SECTOR && format_case != FORMAT_TORN_COUNT && format_case != FORMAT_NON_PREFIX) {
        memcpy(bytes + STAMP_OFFSET, second_stamp, sizeof(second_stamp));
    } else if (offset == 2 * FLASH_SECTOR && (format_case == FORMAT_TORN_MAGIC || format_case == FORMAT_NON_PREFIX)) {
        memcpy(bytes + STAMP_OFFSET, third_stamp, sizeof(third_stamp));
        if (format_case == FORMAT_TORN_MAGIC) {
            bytes[STAMP_OFFSET + 1] |= 0x80;
        }
    }
    if (format_case == FORMAT_FOREIGN_DATA && offset == FLASH_BYTES - FLASH_SECTOR) {
        bytes[sizeof(first_stamp) + STAMP_OFFSET + 10] = 0x37;
    }
    return ESP_OK;
}

esp_err_t esp_vfs_spiffs_register(const esp_vfs_spiffs_conf_t *config)
{
    assert(strcmp(config->base_path, "/audio") == 0 && strcmp(config->partition_label, "audio") == 0);
    assert(!audio_store_reserve_usb_capture());
    ++mount_calls;
    if (config->format_if_mount_failed) {
        assert(format_case != FORMAT_NONE && format_case != FORMAT_MOUNTED);
        ++format_calls;
        return ESP_OK;
    }
    return (format_case == FORMAT_NONE || format_case == FORMAT_MOUNTED) ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_spiffs_info(const char *label, size_t *total, size_t *used)
{
    assert(strcmp(label, "audio") == 0);
    *total = audio_partition.size;
    *used = 0;
    DIR *dir = opendir("/audio");
    assert(dir);
    for (struct dirent *entry = readdir(dir); entry; entry = readdir(dir)) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        char path[512];
        struct stat info;
        const int size = snprintf(path, sizeof(path), "/audio/%s", entry->d_name);
        assert(size > 0 && size < sizeof(path));
        assert(stat(path, &info) == 0 && info.st_size >= 0);
        *used += (size_t)info.st_size;
    }
    closedir(dir);
    return ESP_OK;
}

esp_err_t nvs_open(const char *space, nvs_open_mode_t mode, nvs_handle_t *handle)
{
    assert(strcmp(space, "audio_store") == 0);
    if (host_fail_at("sequence-unavailable")) return ESP_FAIL;
    if (mode == NVS_READWRITE) {
        assert(!host_assert_read_only);
        *handle = 2;
        return ESP_OK;
    }
    assert(mode == NVS_READONLY);
    if (host_fail_at("tombstoned")) {
        persisted_deleted_id = 2;
    } else {
        FILE *file = fopen("deleted-id", "rb");
        if (!file) {
            return errno == ENOENT ? ESP_ERR_NVS_NOT_FOUND : ESP_FAIL;
        }
        assert(fread(&persisted_deleted_id, sizeof(persisted_deleted_id), 1, file) == 1 && fclose(file) == 0);
    }
    *handle = 1;
    return ESP_OK;
}

esp_err_t nvs_get_u32(nvs_handle_t handle, const char *key, uint32_t *value)
{
    assert(handle == 1 && strcmp(key, "deleted_id") == 0);
    *value = persisted_deleted_id;
    return ESP_OK;
}

esp_err_t nvs_set_u32(nvs_handle_t handle, const char *key, uint32_t value)
{
    assert(handle == 2 && strcmp(key, "deleted_id") == 0 && value > persisted_deleted_id);
    persisted_deleted_id = value;
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    assert(handle == 2);
    FILE *file = fopen("deleted-id", "wb");
    assert(file && fwrite(&persisted_deleted_id, sizeof(persisted_deleted_id), 1, file) == 1 && fclose(file) == 0);
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle) { assert(handle == 1 || handle == 2); }

esp_err_t bsp_mic_record_begin(size_t count)
{
    assert(!capture_open && count && count % 48000 == 0);
    const audio_store_status_t status = audio_store_status();
    assert(status.recording && !status.capturing);
    if (capture_begin_error != ESP_OK) {
        return capture_begin_error;
    }
    capture_open = true;
    capture_frames = 0;
    remaining_capture_samples = count;
    return ESP_OK;
}

TickType_t xTaskGetTickCount(void) { return capture_ticks; }

size_t bsp_mic_record_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms)
{
    assert(capture_open && capacity == FRAME_SAMPLES && timeout_ms == 1000);
    const audio_store_status_t status = audio_store_status();
    assert(status.recording && status.capturing == (capture_frames != 0));
    assert(status.capture_level == (capture_frames ? 32716 : 0));
    if (capture_frames == 1) {
        capture_ticks += pdMS_TO_TICKS(120);
        assert(audio_store_status().capturing && audio_store_status().capture_level == 0);
    }
    assert(remaining_capture_samples >= capacity);
    if (capture_frames + 1 == timeout_frame) {
        return 0;
    }
    static const uint8_t sample[] = {0x19, 0x34, 0x80};
    assert(sizeof(sample) == BSP_MIC_SAMPLE_BYTES);
    for (size_t i = 0; i < capacity; ++i) {
        memcpy(pcm + i * sizeof(sample), sample, sizeof(sample));
    }
    remaining_capture_samples -= capacity;
    capture_ticks += pdMS_TO_TICKS(FRAME_MS);
    if (++capture_frames == frames_before_stop) {
        assert(audio_store_stop() == ESP_OK);
        assert(audio_store_status().stopping);
    }
    return capacity;
}

esp_err_t bsp_mic_record_end(void)
{
    const audio_store_status_t status = audio_store_status();
    assert(capture_open && status.recording && !status.capturing && status.stopping && status.capture_level == 0);
    assert(!audio_store_reserve_update());
    capture_open = false;
    if (capture_end_error != ESP_OK) {
        return capture_end_error;
    }
    return remaining_capture_samples ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

esp_audio_err_t esp_opus_enc_open(void *config, uint32_t size, void **encoder)
{
    const esp_opus_enc_config_t *opus = config;
    assert(size == sizeof(*opus) && opus->sample_rate == 48000 && opus->channel == 1);
    assert(opus->bits_per_sample == 16 && opus->bitrate == 32000);
    assert(opus->frame_duration == ESP_OPUS_ENC_FRAME_DURATION_20_MS);
    assert(!audio_store_status().capturing);
    if (encoder_open_error != ESP_AUDIO_ERR_OK) {
        return encoder_open_error;
    }
    *encoder = &capture_open;
    return ESP_AUDIO_ERR_OK;
}

esp_audio_err_t esp_opus_enc_get_info(void *encoder, esp_audio_enc_info_t *info)
{
    assert(encoder == &capture_open);
    *info = (esp_audio_enc_info_t){0};
    return ESP_AUDIO_ERR_OK;
}

esp_audio_err_t esp_opus_enc_get_frame_size(void *encoder, int *input, int *output)
{
    assert(encoder == &capture_open);
    *input = FRAME_SAMPLES * sizeof(int16_t);
    *output = sizeof(opus_silence);
    return ESP_AUDIO_ERR_OK;
}

esp_audio_err_t esp_opus_enc_process(void *encoder, esp_audio_enc_in_frame_t *input,
                                    esp_audio_enc_out_frame_t *output)
{
    assert(encoder == &capture_open && input->len == FRAME_SAMPLES * sizeof(int16_t));
    assert(output->len >= sizeof(opus_silence));
    if (capture_frames == encoder_fail_frame) {
        return ESP_AUDIO_ERR_MEM_LACK;
    }
    for (unsigned i = 0; i < FRAME_SAMPLES; ++i) {
        int16_t sample;
        memcpy(&sample, input->buffer + i * sizeof(sample), sizeof(sample));
        assert(sample == -32716);
    }
    memcpy(output->buffer, opus_silence, sizeof(opus_silence));
    output->encoded_bytes = sizeof(opus_silence);
    return ESP_AUDIO_ERR_OK;
}

void esp_opus_enc_close(void *encoder)
{
    assert(encoder == &capture_open && !capture_open);
}

typedef struct {
    muxer_data_callback send;
    void *context;
    unsigned sequence, frames, buffered;
    uint8_t packets[PACKETS_PER_PAGE * OPUS_BYTES];
} muxer_t;

static void store_le32(uint8_t *bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        bytes[i] = value >> (8 * i);
    }
}

static uint32_t load_le32(const uint8_t *bytes)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) {
        value |= (uint32_t)bytes[i] << (8 * i);
    }
    return value;
}

static uint32_t page_crc(const uint8_t *data, size_t size)
{
    uint32_t crc = 0;
    for (size_t i = 0; i < size; ++i) {
        crc ^= (uint32_t)data[i] << 24;
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x80000000U) ? (crc << 1) ^ 0x04c11db7U : crc << 1;
        }
    }
    return crc;
}

static void send_page(muxer_t *muxer, uint8_t flags, unsigned granule, const uint8_t *data,
                      unsigned segments, uint8_t segment_bytes)
{
    uint8_t page[PAGE_HEADER + PACKETS_PER_PAGE + sizeof(muxer->packets)] = "OggS";
    const size_t size = PAGE_HEADER + segments + segments * segment_bytes;
    assert(size <= sizeof(page));
    page[5] = flags;
    store_le32(page + 6, granule);
    store_le32(page + 14, 107);
    store_le32(page + 18, muxer->sequence++);
    page[26] = segments;
    memset(page + PAGE_HEADER, segment_bytes, segments);
    memcpy(page + PAGE_HEADER + segments, data, segments * segment_bytes);
    store_le32(page + 22, page_crc(page, size));
    esp_muxer_data_info_t output = {.data = page, .size = size};
    assert(muxer->send(&output, muxer->context) == 0);
}

esp_muxer_err_t ogg_muxer_register(void) { return ESP_MUXER_ERR_OK; }

esp_muxer_handle_t esp_muxer_open(esp_muxer_config_t *config, uint32_t size)
{
    assert(size == sizeof(ogg_muxer_config_t) && config->muxer_type == ESP_MUXER_TYPE_OGG);
    muxer_t *muxer = calloc(1, sizeof(*muxer));
    assert(muxer);
    muxer->send = config->data_cb;
    muxer->context = config->ctx;
    return muxer;
}

esp_muxer_err_t esp_muxer_add_audio_stream(esp_muxer_handle_t handle, esp_muxer_audio_stream_info_t *info, int *index)
{
    assert(info->codec == ESP_MUXER_ADEC_OPUS && info->channel == 1 && info->bits_per_sample == 16);
    assert(info->sample_rate == 48000 && info->min_packet_duration == FRAME_MS);
    static const uint8_t head[19] = {'O','p','u','s','H','e','a','d',1,1,0,0,0x80,0xbb};
    static const uint8_t tags[16] = {'O','p','u','s','T','a','g','s'};
    send_page(handle, 2, 0, head, 1, sizeof(head));
    send_page(handle, 0, 0, tags, 1, sizeof(tags));
    *index = 0;
    return ESP_MUXER_ERR_OK;
}

static void flush_audio_page(muxer_t *muxer, unsigned granule)
{
    send_page(muxer, 0, granule, muxer->packets, muxer->buffered, OPUS_BYTES);
    muxer->buffered = 0;
}

esp_muxer_err_t esp_muxer_add_audio_packet(esp_muxer_handle_t handle, int index, esp_muxer_audio_packet_t *packet)
{
    muxer_t *muxer = handle;
    assert(index == 0 && packet->pts == muxer->frames * FRAME_MS && packet->len == OPUS_BYTES);
    if (muxer->buffered == PACKETS_PER_PAGE) {
        flush_audio_page(muxer, muxer->frames * FRAME_SAMPLES);
    }
    memcpy(muxer->packets + muxer->buffered * OPUS_BYTES, packet->data, OPUS_BYTES);
    ++muxer->buffered;
    ++muxer->frames;
    return ESP_MUXER_ERR_OK;
}

esp_muxer_err_t esp_muxer_close(esp_muxer_handle_t handle)
{
    muxer_t *muxer = handle;
    if (fail_muxer_close) {
        free(muxer);
        return ESP_MUXER_ERR_WRITE_DATA;
    }
    if (muxer->buffered) {
        // Reproduce the ESP muxer's final page without EOS and with the last packet's start granule.
        flush_audio_page(muxer, (muxer->frames - 1) * FRAME_SAMPLES);
    }
    free(muxer);
    return ESP_MUXER_ERR_OK;
}

static void check_idle(unsigned count, uint32_t latest, esp_err_t error)
{
    const audio_store_status_t status = audio_store_status();
    assert(status.ready && !status.recording && !status.capturing && !status.stopping);
    assert(status.count == count && status.latest_id == latest && status.last_error == error);
}

static void check_storage_mode(audio_store_mode_t mode, esp_err_t error, uint32_t reclaim_before)
{
    const audio_store_status_t status = audio_store_status();
    assert(status.mode == mode && status.protection_error == error && status.reclaim_before_id == reclaim_before);
}

static uint32_t check_recording(uint32_t id, uint8_t emotion, unsigned expected_frames)
{
    audio_store_clip_t clips[2];
    size_t count = 0;
    assert(audio_store_list(0, clips, 2, &count) == ESP_OK && count > 0);
    uint32_t length = 0;
    for (size_t i = 0; i < count; ++i) {
        if (clips[i].id == id) {
            length = clips[i].bytes;
        }
    }
    assert(length > 0);

    audio_store_metadata_t metadata;
    assert(audio_store_metadata(id, false, &metadata) == ESP_OK);
    assert(metadata.emotion == emotion && metadata.sample_count == expected_frames * FRAME_SAMPLES);
    assert(!metadata.has_color);

    uint8_t *bytes = malloc(length);
    assert(bytes);
    for (uint32_t offset = 0; offset < length; offset += count) {
        const uint32_t remaining = length - offset;
        const size_t block = remaining < REPLAY_CHUNK ? remaining : REPLAY_CHUNK;
        assert(audio_store_read(id, offset, bytes + offset, block, &count) == ESP_OK && count == block);
    }
    uint8_t ignored;
    assert(audio_store_read(id, length, &ignored, 1, &count) == ESP_OK && !count);
    if (live_id == id) {
        // Includes the final page with the fixed granule, EOS bit and recomputed CRC.
        assert(length == live_bytes && !memcmp(bytes, streamed_clip, length));
    }

    unsigned pages = 0;
    unsigned frames = 0;
    for (size_t offset = 0; offset < length; ++pages) {
        uint8_t *page = bytes + offset;
        assert(length - offset >= PAGE_HEADER);
        assert(memcmp(page, "OggS", 4) == 0 && load_le32(page + 18) == pages);
        const unsigned segments = page[26];
        size_t size = PAGE_HEADER + segments;
        assert(segments && size <= length - offset);
        for (unsigned i = 0; i < segments; ++i) {
            size += page[PAGE_HEADER + i];
        }
        assert(size <= length - offset);
        if (pages >= 2) {
            frames += segments;
            assert(load_le32(page + 6) == frames * FRAME_SAMPLES && load_le32(page + 10) == 0);
        }
        const uint32_t crc = load_le32(page + 22);
        store_le32(page + 22, 0);
        assert(page_crc(page, size) == crc);
        offset += size;
        assert(((page[5] & 4) != 0) == (offset == length));
    }
    free(bytes);
    assert(frames == expected_frames);
    return length;
}

static void check_receipt(uint32_t id, bool expected)
{
    bool synced = !expected;
    assert(audio_store_sync_state(id, &synced) == ESP_OK && synced == expected);
}

static void check_delete_preflight(uint32_t id, esp_err_t expected)
{
    host_assert_read_only = true;
    assert(audio_store_check_delete(id) == expected);
    host_assert_read_only = false;
}

static void check_color(uint32_t id, const uint8_t expected[3])
{
    audio_store_metadata_t metadata;
    assert(audio_store_metadata(id, true, &metadata) == ESP_OK);
    assert(metadata.has_color == (expected != NULL));
    if (expected) {
        assert(memcmp(metadata.rgb, expected, sizeof(metadata.rgb)) == 0);
    }
}

static size_t read_fixture_file(const char *path, uint8_t *bytes, size_t capacity)
{
    FILE *file = fopen(path, "rb");
    assert(file);
    const size_t size = fread(bytes, 1, capacity, file);
    assert(size > 0 && feof(file) && !ferror(file) && fclose(file) == 0);
    return size;
}

static void write_fixture_file(const char *path, const uint8_t *bytes, size_t size)
{
    FILE *file = fopen(path, "wb");
    assert(file && fwrite(bytes, 1, size, file) == size && fclose(file) == 0);
}

static void check_previous_fingerprint(void)
{
    uint32_t size;
    uint8_t digest[AUDIO_STORE_SHA256_BYTES];
    assert(audio_store_fingerprint(1, &size, digest) == ESP_OK && size == previous_size);
    assert(memcmp(digest, previous_digest, sizeof(digest)) == 0);
}

void vTaskDelay(TickType_t ticks)
{
    if (publication_retry_case == RETRY_UNOBSERVED) {
        return;
    }
    const TickType_t expected[] = {pdMS_TO_TICKS(500), pdMS_TO_TICKS(1500)};
    assert(publication_delays < sizeof(expected) / sizeof(expected[0]));
    assert(ticks == expected[publication_delays] && !pending_task);

    const audio_store_status_t status = audio_store_status();
    assert(status.ready && status.recording && !status.capturing && status.stopping);
    assert(status.count == 1 && status.latest_id == 1 && status.capture_sequence == 2);
    assert(!audio_store_reserve_update() && !audio_store_reserve_usb_capture());
    assert(audio_store_record(1, 0) == ESP_ERR_INVALID_STATE);
    // These calls acquire the catalog mutex, as a connected host would between attempts.
    assert(check_recording(1, 3, 1000 / FRAME_MS) == previous_size);
    check_previous_fingerprint();
    assert(host_actions[HOST_AUDIO_RENAME] == 0);

    if (++publication_delays == 1) {
        staged_size = read_fixture_file("/audio/capture.tmp", staged_bytes, sizeof(staged_bytes));
        if (publication_retry_case == RETRY_COLLISION) {
            write_fixture_file("/audio/00000002.opus", occupied_id_contents, sizeof(occupied_id_contents));
        } else if (publication_retry_case == RETRY_DAMAGED_STAGE) {
            // Leave the final page intact. Retrying only a footer check would publish altered audio.
            assert(staged_size > 37);
            staged_bytes[37] ^= 0x40;
            write_fixture_file("/audio/capture.tmp", staged_bytes, staged_size);
        }
    }
}

static void check_metadata_io_retry(void)
{
    audio_store_metadata_t metadata;
    if (!host_fail_at("footer-seek-io")) {
        assert(audio_store_metadata(2, false, &metadata) == ESP_OK);
        assert(metadata.sample_count == SHORT_FRAMES * FRAME_SAMPLES && !metadata.has_color);
    }
    assert(audio_store_metadata(2, true, &metadata) == ESP_FAIL);
    check_color(2, recording_color);
    check_receipt(2, false);
}

static void check_legacy_sidecar(const char *path, uint8_t emotion)
{
    FILE *file = fopen(path, "rb");
    uint8_t bytes[8];
    assert(file && fread(bytes, 1, sizeof(bytes), file) == sizeof(bytes));
    assert(fgetc(file) == EOF && !ferror(file) && fclose(file) == 0);
    assert(bytes[0] == 1 && bytes[1] == emotion);
}

static void check_color_corruption(void)
{
    FILE *file = fopen("/audio/00000002.rgb", "r+b");
    assert(file && fseek(file, 8, SEEK_SET) == 0);
    assert(fputc(0xff, file) == 0xff && fclose(file) == 0);
    check_color(2, NULL);
    check_recording(2, 1, SHORT_FRAMES);

    file = fopen("/audio/00000002.rgb", "r+b");
    assert(file && fseek(file, 8, SEEK_SET) == 0);
    assert(fputc(recording_color[0], file) == recording_color[0] && fclose(file) == 0);
    check_color(2, recording_color);
}

static int write_historical_page(esp_muxer_data_info_t *page, void *context)
{
    FILE *file = context;
    return fwrite(page->data, 1, page->size, file) == page->size ? 0 : -1;
}

static void check_historical_long_recording(void)
{
    enum { FRAMES = 600 * 1000 / FRAME_MS };
    FILE *file = fopen("/audio/00000001.opus", "w+b");
    assert(file);
    muxer_t muxer = {.send = write_historical_page, .context = file};
    esp_muxer_audio_stream_info_t stream = {
        .codec = ESP_MUXER_ADEC_OPUS, .channel = 1, .bits_per_sample = 16,
        .sample_rate = BSP_MIC_SAMPLE_RATE, .min_packet_duration = FRAME_MS,
    };
    int index;
    assert(esp_muxer_add_audio_stream(&muxer, &stream, &index) == ESP_MUXER_ERR_OK);
    uint8_t silence[OPUS_BYTES];
    memcpy(silence, opus_silence, sizeof(silence));
    for (unsigned i = 0; i < FRAMES; ++i) {
        esp_muxer_audio_packet_t packet = {.data = silence, .len = sizeof(silence), .pts = i * FRAME_MS};
        assert(esp_muxer_add_audio_packet(&muxer, index, &packet) == ESP_MUXER_ERR_OK);
    }
    const long tail_start = ftell(file);
    assert(tail_start >= 0);
    send_page(&muxer, 4, FRAMES * FRAME_SAMPLES, muxer.packets, muxer.buffered, OPUS_BYTES);
    const long tail_size = ftell(file) - tail_start;
    assert(tail_size > 0 && tail_size <= UINT16_MAX);
    uint8_t metadata[8] = {1, 3, (uint8_t)tail_size, (uint8_t)(tail_size >> 8)};
    assert(fseek(file, tail_start + 22, SEEK_SET) == 0 && fread(metadata + 4, 1, 4, file) == 4);
    assert(fclose(file) == 0);
    file = fopen("/audio/00000001.meta", "wb");
    assert(file && fwrite(metadata, 1, sizeof(metadata), file) == sizeof(metadata) && fclose(file) == 0);

    assert(audio_store_init() == ESP_OK);
    finish_task();
    check_idle(1, 1, ESP_OK);
    check_recording(1, 3, FRAMES);
    uint32_t length;
    uint8_t digest[AUDIO_STORE_SHA256_BYTES];
    assert(audio_store_fingerprint(1, &length, digest) == ESP_ERR_NOT_FOUND);
    puts("Audio store passed: a historical 600 s Ogg clip and metadata remain readable");
}

static void check_recording_start(void)
{
    audio_store_set_live_sink(capture_live);
    encoder_open_error = ESP_AUDIO_ERR_MEM_LACK;
    assert(audio_store_record(1, 3) == ESP_OK);
    finish_task();
    check_idle(0, 0, ESP_ERR_NO_MEM);
    assert(!capture_open && audio_store_status().capture_sequence == 0);

    encoder_open_error = ESP_AUDIO_ERR_OK;
    capture_begin_error = ESP_ERR_INVALID_STATE;
    assert(audio_store_record(1, 3) == ESP_OK);
    finish_task();
    check_idle(0, 0, ESP_ERR_INVALID_STATE);
    assert(!capture_open && audio_store_status().capture_sequence == 0);

    capture_begin_error = ESP_OK;
    timeout_frame = 1;
    assert(audio_store_record(1, 3) == ESP_OK);
    finish_task();
    check_idle(0, 0, ESP_ERR_TIMEOUT);
    assert(capture_frames == 0 && !capture_open && audio_store_status().capture_sequence == 0);

    timeout_frame = 0;
    // Opus headers alone must never start an upload when opening the mic or reading its first frame fails.
    assert(!live_bytes);
    assert(audio_store_record(1, 3) == ESP_OK);
    assert(audio_store_stop() == ESP_OK);
    const audio_store_status_t pending = audio_store_status();
    assert(pending.recording && !pending.capturing && pending.stopping && pending.capture_sequence == 0);
    assert(!audio_store_reserve_update());
    finish_task();
    check_idle(1, 1, ESP_OK);
    assert(audio_store_status().capture_sequence == 1);
    check_recording(1, 3, 1);
    assert(live_id == 1 && live_bytes && !capture_open);
    audio_store_set_live_sink(NULL);
    puts("Audio store passed: preparation failures stay unconfirmed and an immediate stop still saves captured audio");
}

static void check_low_recording_space(void)
{
    enum { SECONDS = 3, FRAMES = SECONDS * 1000 / FRAME_MS };
    assert(audio_store_status().free_bytes == 17599);
    check_recording(1, 3, LONG_FRAMES);
    check_receipt(1, true);
    assert(audio_store_record(SECONDS + 1, 1) == ESP_ERR_NO_MEM && !pending_task);
    assert(audio_store_record_available(1, recording_color) == ESP_OK);
    finish_task();
    check_idle(2, 2, ESP_OK);
    check_recording(2, 1, FRAMES);
    check_color(2, recording_color);
    check_recording(1, 3, LONG_FRAMES);
    assert(audio_store_delete(1) == ESP_OK);
    assert(audio_store_record(SECONDS + 1, 3) == ESP_OK);
    finish_task();
    check_idle(2, 3, ESP_OK);
    check_recording(3, 3, (SECONDS + 1) * 1000 / FRAME_MS);
}

static void check_ota_mutation_guard(void)
{
    assert(audio_store_record(1, 3) == ESP_OK);
    finish_task();
    assert(audio_store_record(1, 1) == ESP_OK);
    finish_task();
    const uint32_t first_bytes = check_recording(1, 3, 1000 / FRAME_MS);
    const uint32_t second_bytes = check_recording(2, 1, 1000 / FRAME_MS);

    mutation_probe_path = "/audio/sync.tmp";
    assert(audio_store_acknowledge(1, first_bytes) == ESP_OK && mutation_probes == 1);
    check_delete_preflight(0, ESP_ERR_INVALID_ARG);
    check_delete_preflight(1, ESP_OK);
    check_delete_preflight(2, ESP_ERR_NOT_ALLOWED);
    check_delete_preflight(3, ESP_ERR_NOT_FOUND);
    const struct {
        bool (*reserve)(void);
        void (*release)(void);
    } reservations[] = {
        { audio_store_reserve_update, audio_store_release_update },
        { audio_store_reserve_usb_capture, audio_store_release_usb_capture },
    };
    for (size_t i = 0; i < sizeof(reservations) / sizeof(reservations[0]); ++i) {
        assert(reservations[i].reserve());
        assert(audio_store_status().usb_capture == (reservations[i].reserve == audio_store_reserve_usb_capture));
        assert(audio_store_acknowledge(2, second_bytes) == ESP_ERR_INVALID_STATE && mutation_probes == 1);
        assert(audio_store_acknowledge(1, first_bytes) == ESP_OK && mutation_probes == 1);
        check_delete_preflight(1, ESP_ERR_INVALID_STATE);
        assert(audio_store_delete(1) == ESP_ERR_INVALID_STATE);
        struct stat receipt_temp;
        assert(stat("/audio/sync.tmp", &receipt_temp) != 0);
        check_idle(2, 2, ESP_OK);
        check_receipt(1, true);
        check_receipt(2, false);
        assert(check_recording(1, 3, 1000 / FRAME_MS) == first_bytes);
        assert(check_recording(2, 1, 1000 / FRAME_MS) == second_bytes);
        reservations[i].release();
        assert(!audio_store_status().usb_capture);
    }

    // A delayed ACK may land just after a new nose press. Keep existing receipts readable,
    // decline new flash writes during recording and stopping, then allow the phone to retry.
    assert(audio_store_record_available(1, recording_color) == ESP_OK);
    assert(audio_store_acknowledge(2, second_bytes) == ESP_ERR_INVALID_STATE && mutation_probes == 1);
    assert(audio_store_acknowledge(1, first_bytes) == ESP_OK && mutation_probes == 1);
    assert(audio_store_stop() == ESP_OK);
    assert(audio_store_acknowledge(2, second_bytes) == ESP_ERR_INVALID_STATE && mutation_probes == 1);
    assert(audio_store_acknowledge(1, first_bytes) == ESP_OK && mutation_probes == 1);
    mutation_probe_path = NULL;
    finish_task();
    check_idle(3, 3, ESP_OK);
    audio_store_metadata_t captured;
    assert(audio_store_metadata(3, true, &captured) == ESP_OK && captured.sample_count == FRAME_SAMPLES);
    check_receipt(2, false);

    mutation_probe_path = "/audio/sync.tmp";
    host_fail_receipt_rename = true;
    assert(audio_store_acknowledge(2, second_bytes) == ESP_FAIL && mutation_probes == 2);
    assert(audio_store_reserve_update());
    audio_store_release_update();
    assert(audio_store_reserve_usb_capture());
    audio_store_release_usb_capture();
    host_fail_receipt_rename = false;
    assert(audio_store_acknowledge(2, second_bytes) == ESP_OK && mutation_probes == 3);

    mutation_probe_path = "/audio/00000001.opus";
    assert(audio_store_delete(1) == ESP_OK && mutation_probes == 4);
    mutation_probe_path = NULL;
    check_idle(2, 3, ESP_OK);
    check_receipt(2, true);
    assert(audio_store_reserve_update());
    audio_store_release_update();
    puts("Audio store passed: USB upgrade and raw capture exclude flash mutations and preserve read-only playback");
}

static void record(void)
{
    audio_store_set_live_sink(capture_live);
    check_idle(0, 0, ESP_OK);
    assert(audio_store_record(0, 3) == ESP_ERR_INVALID_ARG);
    assert(audio_store_record(61, 3) == ESP_ERR_INVALID_ARG);
    assert(audio_store_record(600, 3) == ESP_ERR_INVALID_ARG);
    assert(!pending_task && !capture_open);
    check_idle(0, 0, ESP_OK);
    assert(audio_store_reserve_update());
    assert(!audio_store_reserve_update());
    assert(!audio_store_reserve_usb_capture());
    assert(audio_store_record(1, 2) == ESP_ERR_INVALID_STATE && !pending_task);
    audio_store_release_update();
    assert(audio_store_reserve_usb_capture());
    assert(audio_store_status().usb_capture && !audio_store_status().recording);
    assert(!audio_store_reserve_usb_capture() && !audio_store_reserve_update());
    assert(audio_store_record(1, 2) == ESP_ERR_INVALID_STATE && !pending_task);
    audio_store_release_usb_capture();
    assert(!audio_store_status().usb_capture);
    assert(audio_store_record(LONG_SECONDS, 3) == ESP_OK && audio_store_status().recording);
    assert(!audio_store_reserve_update());
    assert(!audio_store_reserve_usb_capture());
    assert(audio_store_record(1, 2) == ESP_ERR_INVALID_STATE);
    finish_task();
    check_idle(1, 1, ESP_OK);
    assert(capture_frames == LONG_FRAMES && remaining_capture_samples == 0);
    assert(audio_store_reserve_usb_capture());
    audio_store_release_usb_capture();
    assert(audio_store_reserve_update());
    audio_store_release_update();
    const uint32_t length = check_recording(1, 3, LONG_FRAMES);
    assert(live_id == 1 && streamed_while_capturing);
    check_legacy_sidecar("/audio/00000001.meta", 3);
    check_color(1, NULL);
    check_receipt(1, false);
    assert(audio_store_acknowledge(1, length - 1) == ESP_ERR_INVALID_SIZE);
    check_receipt(1, false);
    assert(audio_store_acknowledge(1, length) == ESP_OK);
    assert(audio_store_acknowledge(1, length) == ESP_OK);
    check_receipt(1, true);

    timeout_frame = 1;
    assert(audio_store_record(1, 1) == ESP_OK);
    finish_task();
    check_idle(1, 1, ESP_ERR_TIMEOUT);
    assert(capture_frames == 0 && !capture_open);
    struct stat info;
    assert(stat("/audio/recording.tmp", &info) != 0 && stat("/audio/metadata.tmp", &info) != 0);

    timeout_frame = 0;
    frames_before_stop = SHORT_FRAMES;
    uint8_t color[3];
    memcpy(color, recording_color, sizeof(color));
    assert(audio_store_record_with_color(1, 1, color) == ESP_OK);
    memset(color, 0x54, sizeof(color));
    finish_task();
    check_idle(2, 2, ESP_OK);
    assert(capture_frames == SHORT_FRAMES && remaining_capture_samples > 0);
    check_recording(2, 1, SHORT_FRAMES);
    assert(live_id == 2);
    audio_store_set_live_sink(NULL);
    check_legacy_sidecar("/audio/00000002.meta", 1);
    check_color(2, recording_color);
    check_color_corruption();
    check_receipt(2, false);
    FILE *orphan = fopen("/audio/00000003.rgb", "wb");
    assert(orphan && fputc(1, orphan) == 1 && fclose(orphan) == 0);
    FILE *temp = fopen("/audio/color.tmp", "wb");
    assert(temp && fputc(1, temp) == 1 && fclose(temp) == 0);
    puts("Audio store passed: 60 s, 3000 frames, block reads, EOS/CRC, receipt retry, timeout recovery and early stop");
}

static void check_no_staging_files(void)
{
    struct stat info;
    assert(stat("/audio/commit.tmp", &info) != 0);
    assert(stat("/audio/recording.tmp", &info) != 0);
    assert(stat("/audio/capture.tmp", &info) != 0);
    assert(stat("/audio/capture.intent", &info) != 0);
    assert(stat("/audio/metadata.tmp", &info) != 0);
    assert(stat("/audio/color.tmp", &info) != 0);
    assert(stat("/audio/digest.tmp", &info) != 0);
}

static void check_next_recording(uint32_t id)
{
    assert(audio_store_record(1, 0) == ESP_OK);
    finish_task();
    check_idle(id, id, ESP_OK);
    audio_store_metadata_t metadata;
    assert(audio_store_metadata(id, true, &metadata) == ESP_OK && metadata.emotion == 0 && !metadata.has_color);
    check_no_staging_files();
}

static void check_same_boot_publication_retry(publication_retry_case_t scenario)
{
    assert(audio_store_record(1, 3) == ESP_OK);
    finish_task();
    assert(audio_store_fingerprint(1, &previous_size, previous_digest) == ESP_OK);
    memset(host_actions, 0, sizeof(host_actions));

    publication_retry_case = scenario;
    if (scenario == RETRY_COLOR) {
        host_color_rename_failures = 4;
    } else {
        host_marker_write_failures = scenario == RETRY_PERSISTENT ? 100 : 2;
    }
    frames_before_stop = SHORT_FRAMES;
    assert(audio_store_record_with_color(1, 1, recording_color) == ESP_OK);
    finish_task();
    publication_retry_case = RETRY_UNOBSERVED;

    const bool recovered = scenario == RETRY_COLOR || scenario == RETRY_MARKER;
    assert(publication_delays == (scenario == RETRY_COLOR || scenario == RETRY_PERSISTENT ? 2u : 1u));
    assert(host_actions[HOST_AUDIO_RENAME] == (recovered ? 1u : 0u));
    check_previous_fingerprint();

    uint8_t bytes[sizeof(staged_bytes)];
    if (recovered) {
        check_idle(2, 2, ESP_OK);
        assert(check_recording(2, 1, SHORT_FRAMES) == staged_size);
        check_color(2, recording_color);
        size_t read;
        assert(audio_store_read(2, 0, bytes, sizeof(bytes), &read) == ESP_OK && read == staged_size);
        assert(memcmp(bytes, staged_bytes, staged_size) == 0);
        uint32_t size;
        uint8_t digest[AUDIO_STORE_SHA256_BYTES], expected_digest[AUDIO_STORE_SHA256_BYTES];
        assert(mbedtls_sha256(staged_bytes, staged_size, expected_digest, 0) == 0);
        assert(audio_store_fingerprint(2, &size, digest) == ESP_OK && size == staged_size);
        assert(memcmp(digest, expected_digest, sizeof(digest)) == 0);
        check_no_staging_files();
        check_next_recording(3);
        return;
    }

    check_idle(1, 1, ESP_MUXER_ERR_WRITE_DATA);
    assert(audio_store_record(1, 0) == ESP_ERR_INVALID_STATE && !pending_task);
    assert(read_fixture_file("/audio/capture.tmp", bytes, sizeof(bytes)) == staged_size);
    assert(memcmp(bytes, staged_bytes, staged_size) == 0);
    struct stat info;
    assert(stat("/audio/capture.intent", &info) == 0);
    if (scenario == RETRY_COLLISION) {
        assert(read_fixture_file("/audio/00000002.opus", bytes, sizeof(bytes)) == sizeof(occupied_id_contents));
        assert(memcmp(bytes, occupied_id_contents, sizeof(occupied_id_contents)) == 0);
    } else {
        assert(stat("/audio/00000002.opus", &info) != 0);
    }
}

static void check_catalog_clips(void)
{
    check_recording(1, 3, LONG_FRAMES);
    check_recording(2, 1, SHORT_FRAMES);
    check_receipt(1, true);
    check_receipt(2, false);
    check_color(2, recording_color);
}

static void stage_space_blocked_capture(esp_err_t expected)
{
    check_idle(2, 2, ESP_OK);
    if (host_fail_at("space-repeated") || host_fail_at("space-retry-io")) {
        assert(audio_store_acknowledge(2, check_recording(2, 1, SHORT_FRAMES)) == ESP_OK);
    }
    frames_before_stop = SHORT_FRAMES;
    assert(audio_store_record_with_color(1, 3, recording_color) == ESP_OK);
    finish_task();
    check_idle(2, 2, expected);
    if (expected == ESP_ERR_NO_MEM) {
        check_storage_mode(AUDIO_STORE_RECLAIM_ONLY, expected, 3);
    } else {
        check_storage_mode(AUDIO_STORE_RECOVERY_READ_ONLY, expected, 0);
    }
}

static void delete_for_space(uint32_t id, unsigned expected_count)
{
    check_delete_preflight(id, ESP_OK);
    assert(audio_store_reserve_update());
    check_storage_mode(AUDIO_STORE_OTA_RESERVED, ESP_ERR_NO_MEM, 0);
    check_delete_preflight(id, ESP_ERR_INVALID_STATE);
    assert(audio_store_delete(id) == ESP_ERR_INVALID_STATE && !pending_task);
    audio_store_release_update();
    check_storage_mode(AUDIO_STORE_RECLAIM_ONLY, ESP_ERR_NO_MEM, 3);
    // Paused recovery is compatible with raw capture. Its deletion and restart can wait for a new request.
    assert(audio_store_reserve_usb_capture());
    check_delete_preflight(id, ESP_ERR_INVALID_STATE);
    assert(audio_store_delete(id) == ESP_ERR_INVALID_STATE && !pending_task);
    check_receipt(id, true);
    audio_store_release_usb_capture();
    check_delete_preflight(id, ESP_OK);
    assert(audio_store_delete(id) == ESP_OK && pending_task && !audio_store_reserve_update());
    assert(!audio_store_reserve_usb_capture());
    assert(audio_store_status().count == expected_count && !audio_store_status().recording);
    assert(audio_store_record(1, 0) == ESP_ERR_INVALID_STATE);
    check_storage_mode(AUDIO_STORE_RECLAIM_PUBLISHING, ESP_ERR_NO_MEM, 0);
    if (id == 1 && (host_fail_at("space-repeated") || host_fail_at("space-retry-io"))) {
        check_delete_preflight(2, ESP_ERR_INVALID_STATE);
    }
    const unsigned before = mutation_probes;
    mutation_probe_path = "/audio/commit.tmp";
    finish_task();
    mutation_probe_path = NULL;
    assert(mutation_probes > before);
    assert(audio_store_reserve_update());
    audio_store_release_update();
    assert(audio_store_reserve_usb_capture());
    audio_store_release_usb_capture();
}

static void check_reclaiming_space(void)
{
    check_idle(2, 2, ESP_ERR_NO_MEM);
    check_recording(1, 3, LONG_FRAMES);
    check_receipt(1, true);
    check_recording(2, 1, SHORT_FRAMES);
    const bool repeated = host_fail_at("space-repeated");
    const bool retry_io = host_fail_at("space-retry-io");
    check_receipt(2, repeated || retry_io);
    if (!repeated && !retry_io) {
        assert(audio_store_delete(2) == ESP_ERR_INVALID_STATE && !pending_task);
    }
    delete_for_space(1, 1);
    if (retry_io) {
        // The original space failure was known. The new failure no longer authorizes reclamation.
        check_idle(1, 2, ESP_MUXER_ERR_WRITE_DATA);
        check_storage_mode(AUDIO_STORE_RECOVERY_READ_ONLY, ESP_MUXER_ERR_WRITE_DATA, 0);
        check_delete_preflight(2, ESP_ERR_INVALID_STATE);
        assert(audio_store_delete(2) == ESP_ERR_INVALID_STATE && !pending_task);
        return;
    }
    if (repeated) {
        // The earlier deletion succeeded even though retrying the new recording is still out of space.
        check_idle(1, 2, ESP_ERR_NO_MEM);
        check_receipt(2, true);
        delete_for_space(2, 0);
    }
    check_idle(repeated ? 1 : 2, 3, ESP_OK);
    check_storage_mode(AUDIO_STORE_NORMAL, ESP_OK, 0);
    if (!repeated) {
        check_recording(2, 1, SHORT_FRAMES);
        check_color(2, recording_color);
    }
    check_recording(3, 3, SHORT_FRAMES);
    check_color(3, recording_color);
    check_receipt(3, false);
    check_no_staging_files();
    frames_before_stop = 0;
    assert(audio_store_record(1, 0) == ESP_OK);
    finish_task();
    check_idle(repeated ? 2 : 3, 4, ESP_OK);
}

static void seed_without_receipts(void)
{
    assert(audio_store_record(LONG_SECONDS, 3) == ESP_OK);
    finish_task();
    frames_before_stop = SHORT_FRAMES;
    assert(audio_store_record_with_color(1, 1, recording_color) == ESP_OK);
    finish_task();
    check_idle(2, 2, ESP_OK);
    check_receipt(1, false);
    check_receipt(2, false);
}

static void check_acknowledging_during_reclaim(void)
{
    stage_space_blocked_capture(ESP_ERR_NO_MEM);
    const uint32_t length = check_recording(1, 3, LONG_FRAMES);
    check_receipt(1, false);
    check_receipt(2, false);
    check_delete_preflight(1, ESP_ERR_NOT_ALLOWED);
    check_delete_preflight(3, ESP_ERR_NOT_FOUND);
    assert(audio_store_acknowledge(3, length) == ESP_ERR_NOT_FOUND);
    assert(audio_store_acknowledge(1, length - 1) == ESP_ERR_INVALID_SIZE);

    assert(audio_store_reserve_update());
    assert(audio_store_acknowledge(1, length) == ESP_ERR_INVALID_STATE);
    audio_store_release_update();
    assert(audio_store_reserve_usb_capture());
    assert(audio_store_acknowledge(1, length) == ESP_ERR_INVALID_STATE);
    audio_store_release_usb_capture();

    host_fail_receipt_open = true;
    assert(audio_store_acknowledge(1, length) == ESP_FAIL);
    host_fail_receipt_open = false;
    check_receipt(1, false);
    check_delete_preflight(1, ESP_ERR_NOT_ALLOWED);
    assert(audio_store_delete(1) == ESP_ERR_INVALID_STATE && !pending_task);
    struct stat info;
    assert(stat("/audio/sync.tmp", &info) != 0);
    assert(stat("/audio/capture.tmp", &info) == 0);

    mutation_probe_path = "/audio/sync.tmp";
    const unsigned before = mutation_probes;
    assert(audio_store_acknowledge(1, length) == ESP_OK && mutation_probes == before + 1);
    assert(audio_store_acknowledge(1, length) == ESP_OK && mutation_probes == before + 1);
    mutation_probe_path = NULL;
    check_receipt(1, true);
    check_delete_preflight(1, ESP_OK);
    check_storage_mode(AUDIO_STORE_RECLAIM_ONLY, ESP_ERR_NO_MEM, 3);
    check_idle(2, 2, ESP_ERR_NO_MEM);
    assert(!pending_task);
}

static void check_catalog_scan_retried(void)
{
    assert(host_actions[HOST_CATALOG_READ_ERRORS] == 1 && mount_calls == 1 && format_calls == 0);
    check_idle(2, 2, ESP_OK);
    check_catalog_clips();
    check_next_recording(3);
}

static void check_catalog_unavailable(void)
{
    assert(host_actions[HOST_CATALOG_READ_ERRORS] == 2 && mount_calls == 1 && format_calls == 0);
    const audio_store_status_t unavailable = audio_store_status();
    assert(!unavailable.ready && unavailable.count == 0 && unavailable.latest_id == 0 && unavailable.last_error == ESP_FAIL);
    assert(audio_store_record(1, 0) == ESP_ERR_INVALID_STATE && !pending_task);
    check_delete_preflight(1, ESP_ERR_INVALID_STATE);
    assert(audio_store_delete(1) == ESP_ERR_INVALID_STATE);
    struct stat older_clip;
    assert(stat("/audio/00000002.opus", &older_clip) == 0 && older_clip.st_size > 0);
    bool synced;
    assert(audio_store_sync_state(2, &synced) == ESP_ERR_INVALID_STATE);
    assert(audio_store_acknowledge(2, (uint32_t)older_clip.st_size) == ESP_ERR_INVALID_STATE);
    audio_store_clip_t clips[2];
    size_t count;
    assert(audio_store_list(0, clips, 2, &count) == ESP_ERR_INVALID_STATE);
    assert(audio_store_reserve_update());
    audio_store_release_update();
}

static void check_catalog_transfer_error(void)
{
    check_idle(2, 2, ESP_OK);
    audio_store_clip_t clips[2];
    size_t count;
    host_fail_catalog_list = true;
    assert(audio_store_list(0, clips, 0, &count) == ESP_OK && !count && !host_actions[HOST_CATALOG_READ_ERRORS]);
    assert(audio_store_list(0, clips, 2, &count) == ESP_FAIL && !count && host_actions[HOST_CATALOG_READ_ERRORS] == 1);
    host_fail_catalog_list = false;
    assert(audio_store_list(0, clips, 2, &count) == ESP_OK && count == 2);
}

static void check_catalog_cursor(void)
{
    const char *const first_order[] = {"00000004.opus", "00000002.opus", "00000003.opus", "00000001.opus",
                                       "00000002.meta", "ffffffff.opus", "capture.tmp", NULL};
    const char *const changed_order[] = {"ffffffff.opus", "00000004.opus", "00000003.opus", "00000002.opus",
                                         "00000001.opus", NULL};
    audio_store_clip_t clips[2];
    size_t count = SIZE_MAX;

    host_catalog_order = first_order;
    assert(audio_store_list(0, clips, 2, &count) == ESP_OK && count == 2 && clips[0].id == 4 && clips[1].id == 2);
    host_catalog_order = changed_order;
    assert(audio_store_list(2, clips, 2, &count) == ESP_OK && count == 2 && clips[0].id == 3 && clips[1].id == 2);

    host_catalog_order = first_order;
    assert(audio_store_list_after(0, clips, 2, &count) == ESP_OK && count == 2 && clips[0].id == 1 && clips[1].id == 2);
    assert(clips[0].bytes == 3 && clips[1].bytes == 4);
    host_catalog_order = changed_order;
    assert(audio_store_list_after(clips[1].id, clips, 2, &count) == ESP_OK && count == 2 && clips[0].id == 3 && clips[1].id == 4);
    host_catalog_order = first_order;
    assert(audio_store_list_after(clips[1].id, clips, 2, &count) == ESP_OK && count == 1 && clips[0].id == UINT32_MAX);
    assert(audio_store_list_after(UINT32_MAX, clips, 2, &count) == ESP_OK && count == 0);
    assert(audio_store_list_after(0, NULL, 0, &count) == ESP_OK && count == 0);

    host_fail_catalog_list = true;
    host_catalog_order = first_order;
    assert(audio_store_list_after(0, clips, 1, &count) == ESP_FAIL && count == 0);
    host_catalog_order = NULL;
}

static void check_catalog_during_capture(void)
{
    assert(audio_store_record(1, 0) == ESP_OK && pending_task);
    audio_store_clip_t clip;
    size_t count = SIZE_MAX;
    assert(audio_store_list_after(0, &clip, 1, &count) == ESP_ERR_INVALID_STATE && count == 0);
    finish_task();
    assert(audio_store_list_after(0, &clip, 1, &count) == ESP_OK && count == 1 && clip.id == 1);
}

static void check_capture_prefix(void)
{
    timeout_frame = NEARLY_FULL_FRAMES + 1;
    assert(audio_store_record_with_color(LONG_SECONDS, 3, recording_color) == ESP_OK);
    finish_task();
    check_idle(1, 1, ESP_ERR_TIMEOUT);
    assert(capture_frames == NEARLY_FULL_FRAMES && !capture_open);
    check_recording(1, 3, NEARLY_FULL_FRAMES);
    check_color(1, recording_color);
    check_no_staging_files();

    timeout_frame = SHORT_FRAMES + 1;
    capture_end_error = ESP_ERR_INVALID_RESPONSE;
    assert(audio_store_record(1, 1) == ESP_OK);
    finish_task();
    check_idle(2, 2, ESP_ERR_INVALID_RESPONSE);
    assert(capture_frames == SHORT_FRAMES && !capture_open);
    check_recording(2, 1, SHORT_FRAMES);
    check_no_staging_files();

    // A concurrent I²S error cannot turn an encoder failure into a publishable clip.
    timeout_frame = 0;
    encoder_fail_frame = 4;
    assert(audio_store_record(1, 2) == ESP_OK);
    finish_task();
    check_idle(2, 2, ESP_ERR_INVALID_RESPONSE);
    check_no_staging_files();

    // A captured prefix still needs the muxer to finish writing its Ogg file.
    encoder_fail_frame = 0;
    timeout_frame = SHORT_FRAMES + 1;
    fail_muxer_close = true;
    assert(audio_store_record(1, 2) == ESP_OK);
    finish_task();
    check_idle(2, 2, ESP_MUXER_ERR_WRITE_DATA);
    check_no_staging_files();
}

static void check_capture_fault_at_stop(void)
{
    frames_before_stop = SHORT_FRAMES;
    capture_end_error = ESP_ERR_INVALID_RESPONSE;
    assert(audio_store_record(1, 1) == ESP_OK);
    finish_task();
    check_idle(1, 1, ESP_ERR_INVALID_RESPONSE);
    check_recording(1, 1, SHORT_FRAMES);
    check_no_staging_files();
}

static void stage_colored_clip(void)
{
    check_idle(1, 1, ESP_OK);
    frames_before_stop = SHORT_FRAMES;
    assert(audio_store_record_with_color(1, 1, recording_color) == ESP_OK);
    finish_task();
}

static void check_read_only(unsigned count, uint32_t latest)
{
    const audio_store_status_t status = audio_store_status();
    assert(status.last_error != ESP_OK);
    check_idle(count, latest, status.last_error);
    check_storage_mode(AUDIO_STORE_RECOVERY_READ_ONLY, status.last_error, 0);
    const uint32_t bytes = check_recording(1, 3, 1000 / FRAME_MS);
    bool synced;
    assert(audio_store_sync_state(1, &synced) == ESP_OK);
    if (synced) {
        check_delete_preflight(1, ESP_ERR_INVALID_STATE);
        assert(audio_store_delete(1) == ESP_ERR_INVALID_STATE);
    } else {
        assert(audio_store_acknowledge(1, bytes) == ESP_ERR_INVALID_STATE);
    }
    assert(audio_store_record(1, 0) == ESP_ERR_INVALID_STATE && !pending_task);
    check_idle(count, latest, status.last_error);
    check_storage_mode(AUDIO_STORE_RECOVERY_READ_ONLY, status.last_error, 0);
    assert(audio_store_reserve_update());
    audio_store_release_update();
}

static void check_id_protection(bool exhausted)
{
    const audio_store_mode_t mode = exhausted ? AUDIO_STORE_IDS_EXHAUSTED : AUDIO_STORE_SEQUENCE_PROTECTED;
    const esp_err_t error = exhausted ? ESP_ERR_INVALID_STATE : ESP_FAIL;
    check_storage_mode(mode, error, 0);
    const uint32_t length = check_recording(1, 3, 1000 / FRAME_MS);
    assert(audio_store_record(1, 0) == error && !pending_task);
    check_storage_mode(mode, error, 0);
    assert(audio_store_acknowledge(1, length) == ESP_OK);
    check_delete_preflight(1, exhausted ? ESP_OK : error);
    assert(audio_store_delete(1) == (exhausted ? ESP_OK : error));
    check_storage_mode(mode, error, 0);
}

static void check_commit_retry(void)
{
    stage_colored_clip();
    if (host_fail_at("audio-both-names")) {
        check_idle(1, 1, ESP_MUXER_ERR_WRITE_DATA);
        assert(host_actions[HOST_AUDIO_RENAME] == 1 && host_actions[HOST_MARKER_UNLINK] == 0);
        assert(audio_store_record(1, 0) == ESP_ERR_INVALID_STATE && !pending_task);
        return;
    }
    const bool cleanup_failed = host_fail_at("fail-marker");
    check_idle(2, 2, cleanup_failed ? ESP_MUXER_ERR_WRITE_DATA : ESP_OK);
    check_recording(2, 1, SHORT_FRAMES);
    check_color(2, recording_color);
    const bool retry_audio = host_fail_at("fail-audio-once");
    const bool retry_color = retry_audio || host_fail_at("fail-color-once");
    const bool retry_metadata = retry_color || host_fail_at("fail-metadata-once");
    assert(host_actions[HOST_METADATA_RENAME] == (retry_metadata ? 2 : 1));
    assert(host_actions[HOST_COLOR_RENAME] == (retry_color ? 2 : 1));
    assert(host_actions[HOST_AUDIO_RENAME] == (retry_audio ? 2 : 1));
    assert(host_actions[HOST_MARKER_UNLINK] == (cleanup_failed || host_fail_at("fail-marker-once") ? 2 : 1));
    assert(host_actions[HOST_INTENT_OPEN] == (host_fail_at("fail-capture-intent-once") ? 2 : 1));
    assert(host_actions[HOST_MARKER_OPEN] == (host_fail_at("fail-marker-write-once") ? 2 : 1));
    if (cleanup_failed) {
        assert(audio_store_record(1, 0) == ESP_ERR_INVALID_STATE && !pending_task);
    } else {
        check_no_staging_files();
        check_next_recording(3);
    }
}

static void check_commit_recovery(const char *scenario)
{
    if (strcmp(scenario, "seed") == 0 || strcmp(scenario, "seed-acknowledged") == 0) {
        assert(audio_store_record(1, 3) == ESP_OK);
        finish_task();
        check_idle(1, 1, ESP_OK);
        if (strcmp(scenario, "seed-acknowledged") == 0) {
            assert(audio_store_acknowledge(1, check_recording(1, 3, 1000 / FRAME_MS)) == ESP_OK);
        }
    } else if (strcmp(scenario, "stage") == 0) {
        stage_colored_clip();
        // Crash injections exit before here. Persistent I/O errors keep the pending recording for a later boot.
        assert(host_fail_at("fail-color") || host_fail_at("fail-marker-write"));
        check_read_only(1, 1);
        assert(host_actions[HOST_AUDIO_RENAME] == 0);
        if (host_fail_at("fail-marker-write")) {
            assert(host_actions[HOST_MARKER_OPEN] == 6 && host_actions[HOST_COLOR_RENAME] == 0);
        } else {
            assert(host_actions[HOST_MARKER_OPEN] == 3 && host_actions[HOST_COLOR_RENAME] == 6);
        }
    } else if (strcmp(scenario, "no-capture") == 0) {
        stage_colored_clip();
        check_idle(1, 1, ESP_MUXER_ERR_WRITE_DATA);
        assert(host_actions[HOST_INTENT_OPEN] == 2 && host_actions[HOST_MARKER_OPEN] == 0);
        assert(!capture_frames && !capture_open);
        check_no_staging_files();
    } else if (strcmp(scenario, "retry") == 0) {
        check_commit_retry();
    } else if (strcmp(scenario, "recovered") == 0) {
        check_idle(2, 2, ESP_OK);
        check_recording(1, 3, 1000 / FRAME_MS);
        check_recording(2, 1, SHORT_FRAMES);
        check_color(2, recording_color);
        check_receipt(2, false);
        check_no_staging_files();
        check_next_recording(3);
    } else if (strcmp(scenario, "discarded") == 0) {
        check_idle(1, 1, ESP_OK);
        check_recording(1, 3, 1000 / FRAME_MS);
        check_no_staging_files();
        struct stat info;
        assert(stat("/audio/00000002.meta", &info) != 0 && stat("/audio/00000002.rgb", &info) != 0);
        check_next_recording(2);
    } else if (strcmp(scenario, "keep-target") == 0) {
        check_idle(2, 2, ESP_OK);
        check_recording(1, 3, 1000 / FRAME_MS);
        check_recording(2, 3, 1000 / FRAME_MS);
        check_color(2, NULL);
        check_no_staging_files();
        check_next_recording(3);
    } else if (strcmp(scenario, "read-only") == 0 || strcmp(scenario, "read-only-collision") == 0 ||
               strcmp(scenario, "read-only-newer") == 0) {
        const unsigned count = strcmp(scenario, "read-only") == 0 ? 1 : 2;
        check_read_only(count, strcmp(scenario, "read-only-newer") == 0 ? 3 : count);
        struct stat info;
        assert(stat("/audio/capture.tmp", &info) == 0 && stat("/audio/capture.intent", &info) == 0);
    } else {
        assert(strcmp(scenario, "legacy-read-only") == 0);
        check_read_only(2, 2);
        struct stat info;
        assert(stat("/audio/recording.tmp", &info) == 0 && stat("/audio/commit.tmp", &info) == 0);
    }
}

static void check_initial_format(const char *scenario)
{
    static const struct {
        const char *name;
        format_case_t image;
        bool initialize;
    } cases[] = {
        {"format-blank", FORMAT_BLANK, true},
        {"format-prefix", FORMAT_PREFIX, true},
        {"format-torn-magic", FORMAT_TORN_MAGIC, true},
        {"format-torn-count", FORMAT_TORN_COUNT, true},
        {"format-foreign-data", FORMAT_FOREIGN_DATA, false},
        {"format-bad-magic", FORMAT_BAD_MAGIC, false},
        {"format-non-prefix", FORMAT_NON_PREFIX, false},
        {"format-read-error", FORMAT_READ_ERROR, false},
        {"format-moved", FORMAT_MOVED, false},
        {"format-mounted", FORMAT_MOUNTED, false},
    };
    bool initialize = false;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (strcmp(scenario, cases[i].name) == 0) {
            format_case = cases[i].image;
            initialize = cases[i].initialize;
            break;
        }
    }
    assert(format_case != FORMAT_NONE);
    assert(audio_store_init() == ESP_OK);
    finish_task();
    if (initialize || format_case == FORMAT_MOUNTED) {
        check_idle(0, 0, ESP_OK);
        assert(initialize ? flash_reads * 512 == FLASH_BYTES : flash_reads == 0);
    } else {
        const audio_store_status_t current = audio_store_status();
        assert(!current.ready && current.last_error == ESP_FAIL);
        assert(audio_store_record(1, 0) == ESP_ERR_INVALID_STATE && !pending_task);
        assert(audio_store_status().last_error == ESP_FAIL);
        assert(audio_store_reserve_usb_capture());
        audio_store_release_usb_capture();
    }
    assert(mount_calls == (initialize ? 2 : 1) && format_calls == (initialize ? 1 : 0));
}

static void check_fingerprint(uint32_t id)
{
    uint32_t length;
    uint8_t digest[AUDIO_STORE_SHA256_BYTES];
    assert(audio_store_fingerprint(0, &length, digest) == ESP_ERR_INVALID_ARG);
    assert(audio_store_fingerprint(id, NULL, digest) == ESP_ERR_INVALID_ARG);
    assert(audio_store_fingerprint(id, &length, NULL) == ESP_ERR_INVALID_ARG);
    assert(audio_store_fingerprint(id, &length, digest) == ESP_OK);
    printf("%lu ", (unsigned long)length);
    for (size_t i = 0; i < sizeof(digest); ++i) {
        printf("%02x", (unsigned)digest[i]);
    }
    puts("");
}

static void check_fingerprint_unavailable(void)
{
    uint32_t length;
    uint8_t digest[AUDIO_STORE_SHA256_BYTES];
    assert(audio_store_fingerprint(1, &length, digest) == ESP_ERR_NOT_FOUND);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    uint32_t length;
    uint8_t digest[AUDIO_STORE_SHA256_BYTES];
    assert(audio_store_fingerprint(1, &length, digest) == ESP_ERR_INVALID_STATE);
    if (strcmp(argv[1], "fingerprint-conflict") == 0) {
        const char *path = "/audio/00000002.sha";
        uint8_t original[128], checked[128];
        const size_t size = read_fixture_file(path, original, sizeof(original));
        assert(size > AUDIO_STORE_SHA256_BYTES + sizeof(uint32_t));
        const size_t crc = size - sizeof(uint32_t);
        original[crc - AUDIO_STORE_SHA256_BYTES] ^= 1;
        store_le32(original + crc, page_crc(original, crc));
        write_fixture_file(path, original, size);
        assert(audio_store_init() == ESP_OK);
        finish_task();
        check_idle(2, 2, ESP_ERR_INVALID_RESPONSE);
        check_read_only(2, 2);
        assert(read_fixture_file(path, checked, sizeof(checked)) == size);
        assert(memcmp(checked, original, size) == 0);
        struct stat info;
        assert(stat("/audio/commit.tmp", &info) == 0);
        return 0;
    }
    if (strcmp(argv[1], "historical") == 0) {
        check_historical_long_recording();
        return 0;
    }
    if (strncmp(argv[1], "format-", 7) == 0) {
        check_initial_format(argv[1]);
        return 0;
    }
    assert(audio_store_init() == ESP_OK);
    finish_task();
    if (strcmp(argv[1], "record") == 0) {
        record();
    } else if (strcmp(argv[1], "fingerprint-failure") == 0) {
        stage_colored_clip();
        const bool full = host_fail_at("fingerprint-space");
        check_idle(2, 2, full ? ESP_OK : ESP_MUXER_ERR_WRITE_DATA);
        const uint32_t oldest_size = check_recording(1, 3, 1000 / FRAME_MS);
        check_recording(2, 1, SHORT_FRAMES);
        check_color(2, recording_color);
        assert(audio_store_fingerprint(1, &length, digest) == ESP_OK && length == oldest_size);
        assert(audio_store_fingerprint(2, &length, digest) == ESP_ERR_NOT_FOUND);
        struct stat info;
        assert(stat("/audio/commit.tmp", &info) == 0 && stat("/audio/capture.tmp", &info) != 0);
        assert((stat("/audio/capture.intent", &info) == 0) == !full);
        if (full) {
            check_storage_mode(AUDIO_STORE_NORMAL, ESP_OK, 0);
            assert(audio_store_acknowledge(1, oldest_size) == ESP_OK);
            assert(audio_store_check_delete(1) == ESP_OK);
        } else {
            check_read_only(2, 2);
        }
    } else if (strcmp(argv[1], "fingerprint-retried") == 0) {
        stage_colored_clip();
        assert(host_actions[HOST_DIGEST_OPEN] == 2 && host_actions[HOST_AUDIO_RENAME] == 1);
        assert(audio_store_fingerprint(2, &length, digest) == ESP_OK);
        check_idle(2, 2, ESP_OK);
        check_no_staging_files();
        check_next_recording(3);
    } else if (strcmp(argv[1], "fingerprint-next-stage") == 0) {
        check_idle(2, 2, ESP_OK);
        assert(audio_store_fingerprint(2, &length, digest) == ESP_ERR_NOT_FOUND);
        assert(audio_store_record(1, 0) == ESP_OK);
        finish_task();
        assert(false && "The fixture must stop before writing the new commit marker");
    } else if (strcmp(argv[1], "fingerprint-after-overlap") == 0) {
        check_idle(3, 3, ESP_OK);
        audio_store_metadata_t metadata;
        assert(audio_store_metadata(2, true, &metadata) == ESP_OK && metadata.emotion == 1);
        assert(audio_store_metadata(3, true, &metadata) == ESP_OK && metadata.emotion == 0 &&
               metadata.sample_count == FRAME_SAMPLES * (1000 / FRAME_MS));
        assert(audio_store_fingerprint(3, &length, digest) == ESP_OK);
        check_no_staging_files();
    } else if (strcmp(argv[1], "published-no-fingerprint") == 0) {
        check_idle(2, 2, ESP_OK);
        check_recording(1, 3, 1000 / FRAME_MS);
        assert(audio_store_fingerprint(2, &length, digest) == ESP_ERR_NOT_FOUND);
    } else if (strcmp(argv[1], "published-sequence-protected") == 0) {
        check_idle(2, 2, ESP_FAIL);
        check_storage_mode(AUDIO_STORE_SEQUENCE_PROTECTED, ESP_FAIL, 0);
        assert(audio_store_acknowledge(1, check_recording(1, 3, 1000 / FRAME_MS)) == ESP_OK);
        assert(audio_store_fingerprint(2, &length, digest) == ESP_ERR_NOT_FOUND);
        struct stat info;
        assert(stat("/audio/commit.tmp", &info) == 0);
    } else if (strcmp(argv[1], "fingerprint-both-names") == 0 || strcmp(argv[1], "fingerprint-both-on-boot") == 0) {
        if (host_fail_at("fingerprint-both-names")) {
            stage_colored_clip();
        }
        check_idle(2, 2, ESP_MUXER_ERR_WRITE_DATA);
        check_read_only(2, 2);
        assert(audio_store_fingerprint(1, &length, digest) == ESP_OK);
        struct stat info;
        assert(stat("/audio/commit.tmp", &info) == 0 && stat("/audio/digest.tmp", &info) == 0);
    } else if (strcmp(argv[1], "fingerprint-missing") == 0) {
        check_fingerprint_unavailable();
    } else if (strcmp(argv[1], "fingerprint-delete") == 0) {
        const uint32_t bytes = check_recording(1, 3, 1000 / FRAME_MS);
        assert(audio_store_acknowledge(1, bytes) == ESP_OK);
        assert(audio_store_delete(1) == ESP_OK);
        check_fingerprint_unavailable();
        struct stat info;
        assert(stat("/audio/00000001.sha", &info) != 0);
    } else if (strncmp(argv[1], "fingerprint-read-", 17) == 0) {
        check_fingerprint(strtoul(argv[1] + 17, NULL, 10));
    } else if (strcmp(argv[1], "seed-low-space") == 0) {
        assert(audio_store_record_available(3, NULL) == ESP_OK);
        finish_task();
        assert(audio_store_acknowledge(1, check_recording(1, 3, LONG_FRAMES)) == ESP_OK);
    } else if (strcmp(argv[1], "low-space") == 0) {
        check_low_recording_space();
    } else if (strcmp(argv[1], "no-space") == 0) {
        assert(audio_store_status().free_bytes == 4399);
        assert(audio_store_record_available(1, recording_color) == ESP_ERR_NO_MEM && !pending_task);
        check_idle(0, 0, ESP_ERR_NO_MEM);
    } else if (strcmp(argv[1], "start") == 0) {
        check_recording_start();
    } else if (strcmp(argv[1], "sequence-protected") == 0) {
        check_id_protection(false);
    } else if (strcmp(argv[1], "sequence-exhausted") == 0) {
        check_id_protection(true);
    } else if (strcmp(argv[1], "ota-mutations") == 0) {
        check_ota_mutation_guard();
    } else if (strcmp(argv[1], "capture-prefix") == 0) {
        check_capture_prefix();
    } else if (strcmp(argv[1], "capture-fault-at-stop") == 0) {
        check_capture_fault_at_stop();
    } else if (strcmp(argv[1], "live-retry-color") == 0) {
        check_same_boot_publication_retry(RETRY_COLOR);
    } else if (strcmp(argv[1], "live-retry-marker") == 0) {
        check_same_boot_publication_retry(RETRY_MARKER);
    } else if (strcmp(argv[1], "live-retry-persistent") == 0) {
        check_same_boot_publication_retry(RETRY_PERSISTENT);
    } else if (strcmp(argv[1], "live-retry-collision") == 0) {
        check_same_boot_publication_retry(RETRY_COLLISION);
    } else if (strcmp(argv[1], "live-retry-damaged-stage") == 0) {
        check_same_boot_publication_retry(RETRY_DAMAGED_STAGE);
    } else if (strcmp(argv[1], "space-stage") == 0) {
        stage_space_blocked_capture(ESP_ERR_NO_MEM);
    } else if (strcmp(argv[1], "seed-without-receipts") == 0) {
        seed_without_receipts();
    } else if (strcmp(argv[1], "space-ack-stage") == 0) {
        check_acknowledging_during_reclaim();
    } else if (strcmp(argv[1], "space-live") == 0) {
        stage_space_blocked_capture(ESP_ERR_NO_MEM);
        check_reclaiming_space();
    } else if (strcmp(argv[1], "space-resume") == 0) {
        check_reclaiming_space();
    } else if (strcmp(argv[1], "space-read-only") == 0) {
        stage_space_blocked_capture(ESP_MUXER_ERR_WRITE_DATA);
        check_receipt(1, true);
        check_delete_preflight(1, ESP_ERR_INVALID_STATE);
        assert(audio_store_acknowledge(2, check_recording(2, 1, SHORT_FRAMES)) == ESP_ERR_INVALID_STATE);
        assert(audio_store_delete(1) == ESP_ERR_INVALID_STATE && !pending_task);
        assert(audio_store_reserve_update());
        audio_store_release_update();
    } else if (strcmp(argv[1], "catalog-scan-retried") == 0) {
        check_catalog_scan_retried();
    } else if (strcmp(argv[1], "catalog-stage") == 0) {
        check_idle(2, 2, ESP_OK);
        frames_before_stop = SHORT_FRAMES;
        assert(audio_store_record_with_color(1, 3, recording_color) == ESP_OK);
        finish_task();
        check_idle(2, 2, ESP_MUXER_ERR_WRITE_DATA);
    } else if (strcmp(argv[1], "catalog-unavailable") == 0) {
        check_catalog_unavailable();
    } else if (strcmp(argv[1], "catalog-recovered") == 0) {
        check_idle(3, 3, ESP_OK);
        check_catalog_clips();
        check_color(3, recording_color);
        check_no_staging_files();
    } else if (strcmp(argv[1], "catalog-transfer-error") == 0) {
        check_catalog_transfer_error();
    } else if (strcmp(argv[1], "catalog-cursor") == 0) {
        check_catalog_cursor();
    } else if (strcmp(argv[1], "catalog-during-capture") == 0) {
        check_catalog_during_capture();
    } else if (strcmp(argv[1], "metadata-io") == 0) {
        check_metadata_io_retry();
    } else if (strcmp(argv[1], "metadata-truncated") == 0) {
        audio_store_metadata_t metadata;
        assert(audio_store_metadata(2, false, &metadata) == ESP_ERR_NOT_FOUND);
        assert(audio_store_metadata(2, true, &metadata) == ESP_ERR_NOT_FOUND);
    } else if (strcmp(argv[1], "reopen-prefix") == 0) {
        check_idle(2, 2, ESP_OK);
        check_recording(1, 3, NEARLY_FULL_FRAMES);
        check_color(1, recording_color);
        check_recording(2, 1, SHORT_FRAMES);
        check_next_recording(3);
        puts("Audio store passed: partial capture duration, EOS, CRC, retained errors and restart");
    } else if (strcmp(argv[1], "reopen") == 0) {
        check_idle(2, 2, ESP_OK);
        check_recording(1, 3, LONG_FRAMES);
        const uint32_t color_clip_length = check_recording(2, 1, SHORT_FRAMES);
        check_color(1, NULL);
        check_color(2, recording_color);
        check_receipt(1, true);
        check_receipt(2, false);
        struct stat info;
        assert(stat("/audio/00000003.rgb", &info) != 0 && stat("/audio/color.tmp", &info) != 0);
        assert(audio_store_record(1, 0) == ESP_OK);
        finish_task();
        assert(audio_store_acknowledge(2, color_clip_length) == ESP_OK);
        assert(audio_store_delete(2) == ESP_OK);
        check_idle(2, 3, ESP_OK);
        assert(stat("/audio/00000002.rgb", &info) != 0 && stat("/audio/00000002.meta", &info) != 0);
        puts("Audio store passed: legacy metadata, exact RGB after reopening, corrupt color fallback and sidecar cleanup");
    } else {
        check_commit_recovery(argv[1]);
    }
    return 0;
}
