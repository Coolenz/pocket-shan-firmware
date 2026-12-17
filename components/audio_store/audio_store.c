#include "audio_store.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bsp_audio.h"
#include "esp_log.h"
#include "esp_opus_enc.h"
#include "esp_partition.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "ogg_muxer.h"
#include "sdkconfig.h"

#define STORE_PATH "/audio"
#define STORE_LABEL "audio"
#define TEMP_PATH STORE_PATH "/recording.tmp"
// Older firmware's startup cleanup only recognizes the legacy staging names.
#define CAPTURE_PATH STORE_PATH "/capture.tmp"
#define CAPTURE_INTENT_PATH STORE_PATH "/capture.intent"
#define TEMP_METADATA_PATH STORE_PATH "/metadata.tmp"
#define TEMP_COLOR_PATH STORE_PATH "/color.tmp"
#define TEMP_COMMIT_PATH STORE_PATH "/commit.tmp"
#define TEMP_FINGERPRINT_PATH STORE_PATH "/digest.tmp"
#define TEMP_SYNC_PATH STORE_PATH "/sync.tmp"
#define SEQUENCE_NAMESPACE "audio_store"
#define DELETED_ID_KEY "deleted_id"

#if defined(CONFIG_SPIFFS_USE_MAGIC) && defined(CONFIG_SPIFFS_USE_MAGIC_LENGTH) && CONFIG_SPIFFS_PAGE_SIZE == 256
#define CAN_RECOGNIZE_INITIAL_FORMAT 1
#else
#define CAN_RECOGNIZE_INITIAL_FORMAT 0
#endif

enum {
    BITRATE = 32000, FRAME_MS = 20, FRAME_SAMPLES = BSP_MIC_SAMPLE_RATE * FRAME_MS / 1000,
    CAPTURE_LEVEL_MAX_AGE_MS = 100,
    PAGE_BYTES = 2048, SPACE_PER_SECOND = 4400, STORE_RESERVE = 65536,
    OGG_HEADER_BYTES = 27, OGG_GRANULE_OFFSET = 6, OGG_SERIAL_OFFSET = 14, OGG_SEQUENCE_OFFSET = 18,
    OGG_CRC_OFFSET = 22, OGG_CONTINUED = 1, OGG_BEGIN_STREAM = 2, OGG_END_OF_STREAM = 4,
    MAX_SAVED_CLIP_SECONDS = 600,
    METADATA_VERSION = 1, METADATA_BYTES = 8, COLOR_VERSION = 1,
    COLOR_CRC_OFFSET = METADATA_BYTES + 3, COLOR_BYTES = COLOR_CRC_OFFSET + sizeof(uint32_t),
    COMMIT_VERSION = 1, COMMIT_HAS_COLOR = 1, COMMIT_ID_OFFSET = 6, COMMIT_BYTES_OFFSET = 10,
    COMMIT_TAIL_SIZE_OFFSET = 14, COMMIT_TAIL_CRC_OFFSET = 16,
    COMMIT_CRC_OFFSET = 20, COMMIT_BYTES = COMMIT_CRC_OFFSET + sizeof(uint32_t),
    SYNC_VERSION = 1, SYNC_PREFIX_BYTES = 1 + sizeof(uint32_t),
    SYNC_HEADER_BYTES = 18, SYNC_TAIL_BYTES = 24,
    SYNC_STAMP_BYTES = SYNC_PREFIX_BYTES + SYNC_HEADER_BYTES + SYNC_TAIL_BYTES,
    FINGERPRINT_VERSION = 1, FINGERPRINT_ID_OFFSET = 1,
    FINGERPRINT_STAMP_OFFSET = FINGERPRINT_ID_OFFSET + sizeof(uint32_t),
    FINGERPRINT_SHA_OFFSET = FINGERPRINT_STAMP_OFFSET + SYNC_STAMP_BYTES,
    FINGERPRINT_CRC_OFFSET = FINGERPRINT_SHA_OFFSET + AUDIO_STORE_SHA256_BYTES,
    FINGERPRINT_BYTES = FINGERPRINT_CRC_OFFSET + sizeof(uint32_t),
    SPIFFS_FORMAT_SECTOR_BYTES = 4096, SPIFFS_FORMAT_PAGE_BYTES = 256, SPIFFS_FORMAT_STAMP_BYTES = 4,
    AUDIO_PARTITION_OFFSET = 0xa00000, AUDIO_PARTITION_BYTES = 0x600000,
};

static const char *TAG = "audio_store";
static StaticSemaphore_t store_mutex;
static SemaphoreHandle_t lock;
static StaticSemaphore_t clip_files_mutex;
static SemaphoreHandle_t clip_files_lock;
static audio_store_status_t status;
static TickType_t capture_level_at;
static bool mounting, writing_receipt, update_reserved, publishing_recovery;
static bool recovery_pending;
static uint32_t deleted_id, space_blocked_capture_id;
static esp_err_t sequence_error;

typedef struct {
    unsigned seconds;
    uint32_t id;
    uint8_t emotion;
    bool has_color;
    uint8_t rgb[3];
} recording_request_t;

typedef struct {
    uint16_t size;
    uint32_t crc;
} ogg_tail_t;

typedef struct {
    recording_request_t recording;
    uint32_t bytes;
    ogg_tail_t tail;
} staged_clip_t;

typedef struct {
    uint16_t count;
    uint32_t latest_id;
} clip_catalog_t;

static recording_request_t request;
static audio_store_live_sink_t live_sink;

void audio_store_set_live_sink(audio_store_live_sink_t sink)
{
    live_sink = sink;
}

static esp_err_t recover_staged_clip(uint32_t high_water, esp_err_t sequence_result, bool *keep_final_marker);
static esp_err_t recover_capture(uint32_t high_water, esp_err_t sequence_result, uint32_t expected_id,
                                 uint32_t *blocked_id);
static void discard_recording_temps(void);
static esp_err_t remove_recovery_file(const char *path);
static esp_err_t newest_other_clip(uint32_t skip, uint32_t *latest);
static void remove_clip_sidecar(const char *path);
static esp_err_t save_clip_fingerprint(const staged_clip_t *clip);
static esp_err_t read_clip_color(uint32_t id, const uint8_t base[METADATA_BYTES], audio_store_metadata_t *metadata);

static void clip_path(char path[32], uint32_t id)
{
    snprintf(path, 32, STORE_PATH "/%08" PRIx32 ".opus", id);
}

static void metadata_path(char path[32], uint32_t id)
{
    snprintf(path, 32, STORE_PATH "/%08" PRIx32 ".meta", id);
}

static void color_path(char path[32], uint32_t id)
{
    snprintf(path, 32, STORE_PATH "/%08" PRIx32 ".rgb", id);
}

static void fingerprint_path(char path[32], uint32_t id)
{
    snprintf(path, 32, STORE_PATH "/%08" PRIx32 ".sha", id);
}

static void sync_path(char path[32], uint32_t id)
{
    snprintf(path, 32, STORE_PATH "/%08" PRIx32 ".sync", id);
}

static uint32_t file_id(const char *name, const char *suffix)
{
    if (*name == '/') {
        ++name;
    }
    if (strspn(name, "0123456789abcdef") != 8 || strcmp(name + 8, suffix) != 0) {
        return 0;
    }
    return strtoul(name, NULL, 16);
}

static struct dirent *read_catalog_entry(DIR *dir)
{
    // SPIFFS reports both EOF and an enumeration failure as NULL; only failure sets errno.
    errno = 0;
    return readdir(dir);
}

static esp_err_t finish_catalog_scan(DIR *dir, bool reached_end)
{
    const bool failed = reached_end && errno != 0;
    return closedir(dir) != 0 || failed ? ESP_FAIL : ESP_OK;
}

static void remove_orphan_sidecar(const char *name)
{
    if (*name == '/') {
        ++name;
    }
    uint32_t id = file_id(name, ".sync");
    if (!id) {
        id = file_id(name, ".meta");
    }
    if (!id) {
        id = file_id(name, ".rgb");
    }
    if (!id) {
        id = file_id(name, ".sha");
    }
    if (id) {
        char path[32];
        struct stat info;
        clip_path(path, id);
        if (stat(path, &info) != 0 && errno == ENOENT) {
            snprintf(path, sizeof(path), STORE_PATH "/%.13s", name);
            remove_clip_sidecar(path);
        }
    }
}

static esp_err_t scan_recording_catalog(uint32_t skip, bool clean_orphans, clip_catalog_t *catalog)
{
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        DIR *dir = opendir(STORE_PATH);
        if (!dir) {
            continue;
        }
        clip_catalog_t scanned = {0};
        for (struct dirent *entry = read_catalog_entry(dir); entry; entry = read_catalog_entry(dir)) {
            const uint32_t id = file_id(entry->d_name, ".opus");
            if (id && id != skip) {
                ++scanned.count;
                if (id > scanned.latest_id) {
                    scanned.latest_id = id;
                }
            } else if (!id && clean_orphans) {
                remove_orphan_sidecar(entry->d_name);
            }
        }
        if (finish_catalog_scan(dir, true) == ESP_OK) {
            *catalog = scanned;
            return ESP_OK;
        }
    }
    return ESP_FAIL;
}

static esp_err_t load_deleted_id(uint32_t *value)
{
    *value = 0;
    nvs_handle_t handle;
    esp_err_t result = nvs_open(SEQUENCE_NAMESPACE, NVS_READONLY, &handle);
    if (result == ESP_OK) {
        result = nvs_get_u32(handle, DELETED_ID_KEY, value);
        nvs_close(handle);
    }
    return result == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : result;
}

static esp_err_t store_deleted_id(uint32_t id)
{
    nvs_handle_t handle;
    esp_err_t result = nvs_open(SEQUENCE_NAMESPACE, NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        result = nvs_set_u32(handle, DELETED_ID_KEY, id);
        if (result == ESP_OK) {
            result = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    return result;
}

static uint32_t free_bytes(void)
{
    size_t total, used;
    if (esp_spiffs_info(STORE_LABEL, &total, &used) != ESP_OK) {
        return 0;
    }
    const size_t budget = total * 3 / 4;
    return used + STORE_RESERVE < budget ? budget - used - STORE_RESERVE : 0;
}

static bool partition_can_initialize(const esp_partition_t *partition)
{
    uint32_t buffer[128];
    if (partition->readonly || partition->encrypted || !partition->size || partition->size % sizeof(buffer) != 0) {
        return false;
    }
    const bool recognize_stamps = CAN_RECOGNIZE_INITIAL_FORMAT && partition->address == AUDIO_PARTITION_OFFSET &&
                                  partition->size == AUDIO_PARTITION_BYTES &&
                                  partition->erase_size == SPIFFS_FORMAT_SECTOR_BYTES;
    bool reached_unfinished_sector = false;
    for (size_t offset = 0; offset < partition->size; offset += sizeof(buffer)) {
        if (esp_partition_read(partition, offset, buffer, sizeof(buffer)) != ESP_OK) {
            return false;
        }
        if (recognize_stamps && offset % SPIFFS_FORMAT_SECTOR_BYTES == 0) {
            // ESP-IDF SPIFFS format writes a zero erase count, then magic, at the end of the only lookup page.
            uint8_t *stamp = (uint8_t *)buffer + SPIFFS_FORMAT_PAGE_BYTES - SPIFFS_FORMAT_STAMP_BYTES;
            const uint16_t magic = stamp[0] | (uint16_t)stamp[1] << 8;
            const uint16_t erase_count = stamp[2] | (uint16_t)stamp[3] << 8;
            const uint16_t expected_magic = 0x0529 ^ SPIFFS_FORMAT_PAGE_BYTES ^
                                            ((partition->size - offset) / SPIFFS_FORMAT_SECTOR_BYTES);
            if (reached_unfinished_sector) {
                if (magic != UINT16_MAX || erase_count != UINT16_MAX) {
                    return false;
                }
            } else if (magic != expected_magic || erase_count != 0) {
                // A torn stamp can only clear intended bits. A started magic write follows a complete erase count.
                if ((magic & expected_magic) != expected_magic || (magic != UINT16_MAX && erase_count != 0)) {
                    return false;
                }
                reached_unfinished_sector = true;
            }
            memset(stamp, 0xff, SPIFFS_FORMAT_STAMP_BYTES);
        }
        for (size_t i = 0; i < sizeof(buffer) / sizeof(buffer[0]); ++i) {
            // Object lookup entries and file pages must all be empty, including in unfinished sectors.
            if (buffer[i] != UINT32_MAX) {
                return false;
            }
        }
    }
    return !recognize_stamps || reached_unfinished_sector;
}

static esp_err_t mount_store(void)
{
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                                ESP_PARTITION_SUBTYPE_DATA_SPIFFS, STORE_LABEL);
    if (!partition) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_vfs_spiffs_conf_t config = { .base_path = STORE_PATH, .partition_label = STORE_LABEL, .max_files = 4 };
    esp_err_t result = esp_vfs_spiffs_register(&config);
    if (result == ESP_FAIL && partition_can_initialize(partition)) {
        config.format_if_mount_failed = true;
        result = esp_vfs_spiffs_register(&config);
    }
    if (result != ESP_OK) {
        return result;
    }
    if (ogg_muxer_register() != ESP_MUXER_ERR_OK) {
        return ESP_FAIL;
    }

    clip_catalog_t catalog;
    // Establish that the directory is readable before changing any staged or catalog files.
    result = scan_recording_catalog(0, false, &catalog);
    if (result != ESP_OK) {
        return result;
    }

    uint32_t persisted_deleted_id;
    const esp_err_t sequence_result = load_deleted_id(&persisted_deleted_id);
    if (sequence_result != ESP_OK) {
        ESP_LOGW(TAG, "Recording ID sequence unavailable: %s", esp_err_to_name(sequence_result));
    }
    bool keep_final_marker = false;
    esp_err_t recovery_result = recover_staged_clip(persisted_deleted_id, sequence_result, &keep_final_marker);
    if (recovery_result == ESP_OK) {
        discard_recording_temps();
        if (!keep_final_marker) {
            unlink(TEMP_FINGERPRINT_PATH);
            recovery_result = remove_recovery_file(TEMP_COMMIT_PATH);
        }
    }
    uint32_t blocked_id = 0;
    if (recovery_result == ESP_OK) {
        recovery_result = recover_capture(persisted_deleted_id, sequence_result, 0, &blocked_id);
    }
    const bool read_only = recovery_result != ESP_OK;
    if (read_only) {
        ESP_LOGW(TAG, "Audio recovery deferred: %s", esp_err_to_name(recovery_result));
    } else {
        unlink(TEMP_SYNC_PATH);
    }
    result = scan_recording_catalog(0, !read_only, &catalog);
    if (result != ESP_OK) {
        return result;
    }
    const uint32_t available = free_bytes();
    xSemaphoreTake(lock, portMAX_DELAY);
    deleted_id = persisted_deleted_id;
    sequence_error = sequence_result;
    recovery_pending = read_only;
    space_blocked_capture_id = blocked_id;
    status = (audio_store_status_t){
        .ready = true, .count = catalog.count, .latest_id = catalog.latest_id, .free_bytes = available,
        .last_error = read_only ? recovery_result : sequence_result,
    };
    xSemaphoreGive(lock);
    return ESP_OK;
}

static void initialize(void *arg)
{
    const esp_err_t result = mount_store();
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "Audio storage unavailable: %s", esp_err_to_name(result));
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    if (result != ESP_OK) {
        status.last_error = result;
    }
    mounting = false;
    xSemaphoreGive(lock);
    vTaskDelete(NULL);
}

esp_err_t audio_store_init(void)
{
    lock = xSemaphoreCreateMutexStatic(&store_mutex);
    clip_files_lock = xSemaphoreCreateMutexStatic(&clip_files_mutex);
    mounting = true;
    if (xTaskCreate(initialize, "audio_mount", 6144, NULL, 3, NULL) == pdPASS) {
        return ESP_OK;
    }
    mounting = false;
    status.last_error = ESP_ERR_NO_MEM;
    return ESP_ERR_NO_MEM;
}

typedef struct {
    FILE *file;
    uint32_t id, offset;
    bool streaming;
    uint8_t preamble[256]; // OpusHead and OpusTags may arrive before the microphone has started.
    uint8_t *final_page;
    size_t final_size;
    size_t final_capacity;
    bool final_overflow;
} ogg_output_t;

static int append_ogg(ogg_output_t *output, const uint8_t *data, size_t length)
{
    if (!length) {
        return 0;
    }
    if (fwrite(data, 1, length, output->file) != length) {
        return -1;
    }
    if (live_sink && output->streaming) {
        live_sink(output->id, output->offset, data, length);
    } else if (live_sink && output->offset < sizeof(output->preamble)) {
        // Defer startup bytes. Unusually large metadata is still recoverable by its offset after commit.
        const size_t available = sizeof(output->preamble) - output->offset;
        memcpy(output->preamble + output->offset, data, length < available ? length : available);
    }
    output->offset += length;
    return 0;
}

static int write_ogg(esp_muxer_data_info_t *packet, void *context)
{
    ogg_output_t *output = context;
    if (!output->final_page) {
        return append_ogg(output, packet->data, packet->size);
    }
    if (packet->size > output->final_capacity - output->final_size) {
        output->final_overflow = true;
        return -1;
    }
    memcpy(output->final_page + output->final_size, packet->data, packet->size);
    output->final_size += packet->size;
    return 0;
}

static uint32_t update_ogg_crc32(uint32_t crc, const uint8_t *data, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        crc ^= (uint32_t)data[i] << 24;
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc << 1) ^ ((crc & 0x80000000U) ? 0x04c11db7U : 0);
        }
    }
    return crc;
}

static uint32_t ogg_crc32(const uint8_t *data, size_t size)
{
    return update_ogg_crc32(0, data, size);
}

static uint32_t read_le_u32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static void write_le_u32(uint8_t *bytes, uint32_t value)
{
    for (size_t i = 0; i < sizeof(value); ++i) {
        bytes[i] = value >> (8 * i);
    }
}

static esp_err_t write_final_page(ogg_output_t *output, uint64_t samples, ogg_tail_t *tail)
{
    uint8_t *page = output->final_page;
    const size_t size = output->final_size;
    if (output->final_overflow || size < OGG_HEADER_BYTES || size > UINT16_MAX ||
        memcmp(page, "OggS", 4) != 0 || page[4] != 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const size_t segments = page[OGG_HEADER_BYTES - 1];
    size_t page_size = OGG_HEADER_BYTES + segments;
    if (!segments || page_size > size || page[page_size - 1] == UINT8_MAX) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    for (size_t i = 0; i < segments; ++i) {
        page_size += page[OGG_HEADER_BYTES + i];
    }
    if (page_size != size) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    // esp_muxer 1.2.4 closes the cached page with the final packet's start PTS and no EOS flag.
    page[5] |= OGG_END_OF_STREAM;
    for (size_t i = 0; i < sizeof(samples); ++i) {
        page[OGG_GRANULE_OFFSET + i] = samples >> (8 * i);
    }
    memset(page + OGG_CRC_OFFSET, 0, sizeof(uint32_t));
    const uint32_t crc = ogg_crc32(page, size);
    for (size_t i = 0; i < sizeof(crc); ++i) {
        page[OGG_CRC_OFFSET + i] = crc >> (8 * i);
    }
    // Publish the corrected final granule, EOS flag and CRC, never the muxer's temporary page.
    if (append_ogg(output, page, size) != 0) {
        return ESP_MUXER_ERR_WRITE_DATA;
    }
    *tail = (ogg_tail_t){ .size = size, .crc = crc };
    return ESP_OK;
}

static esp_err_t read_frame(uint8_t *raw, int16_t *pcm, uint16_t *level)
{
    size_t read = 0;
    while (read < FRAME_SAMPLES) {
        const size_t count = bsp_mic_record_read(raw + read * BSP_MIC_SAMPLE_BYTES, FRAME_SAMPLES - read, 1000);
        if (!count) {
            return ESP_ERR_TIMEOUT;
        }
        read += count;
    }
    uint32_t absolute_sum = 0;
    for (size_t i = 0; i < FRAME_SAMPLES; ++i) {
        const uint8_t *sample = raw + i * BSP_MIC_SAMPLE_BYTES;
        const int32_t value = (int16_t)((uint16_t)sample[2] << 8 | sample[1]);
        pcm[i] = (int16_t)value;
        absolute_sum += value < 0 ? -value : value;
    }
    *level = absolute_sum / FRAME_SAMPLES;
    return ESP_OK;
}

static esp_err_t encode_clip(FILE *file, const recording_request_t *active, ogg_tail_t *tail, esp_err_t *capture_error)
{
    const unsigned seconds = active->seconds;
    esp_opus_enc_config_t config = {
        .sample_rate = BSP_MIC_SAMPLE_RATE, .channel = 1, .bits_per_sample = 16, .bitrate = BITRATE,
        .frame_duration = ESP_OPUS_ENC_FRAME_DURATION_20_MS, .application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO,
        .complexity = 1,
    };
    void *encoder = NULL;
    const esp_audio_err_t open_result = esp_opus_enc_open(&config, sizeof(config), &encoder);
    if (open_result != ESP_AUDIO_ERR_OK) {
        ESP_LOGW(TAG, "Opus encoder open failed: %d", open_result);
        return open_result == ESP_AUDIO_ERR_MEM_LACK ? ESP_ERR_NO_MEM : ESP_ERR_NOT_SUPPORTED;
    }

    ogg_output_t ogg = { .file = file, .id = active->id };
    ogg_muxer_config_t mux_config = {
        .base_config = { .muxer_type = ESP_MUXER_TYPE_OGG, .slice_duration = (seconds + 1) * 1000,
                         .data_cb = write_ogg, .ctx = &ogg },
        .page_cache_size = PAGE_BYTES,
    };
    esp_muxer_handle_t mux = esp_muxer_open(&mux_config.base_config, sizeof(mux_config));
    esp_err_t result = ESP_FAIL;
    if (!mux) {
        esp_opus_enc_close(encoder);
        return ESP_ERR_INVALID_STATE;
    }

    esp_audio_enc_info_t codec;
    int stream_index, input_size, output_size;
    unsigned frames_written = 0;
    uint8_t raw[FRAME_SAMPLES * BSP_MIC_SAMPLE_BYTES];
    int16_t pcm[FRAME_SAMPLES];
    uint8_t *encoded = NULL;
    if (esp_opus_enc_get_info(encoder, &codec) != ESP_AUDIO_ERR_OK ||
        esp_opus_enc_get_frame_size(encoder, &input_size, &output_size) != ESP_AUDIO_ERR_OK ||
        input_size != sizeof(pcm) || output_size <= 0) {
        result = ESP_ERR_INVALID_SIZE;
        goto done;
    }
    esp_muxer_audio_stream_info_t stream = {
        .codec = ESP_MUXER_ADEC_OPUS, .channel = 1, .bits_per_sample = 16,
        .sample_rate = BSP_MIC_SAMPLE_RATE, .min_packet_duration = FRAME_MS,
        .codec_spec_info = (void *)codec.codec_spec_info, .spec_info_len = codec.spec_info_len,
    };
    const esp_muxer_err_t stream_result = esp_muxer_add_audio_stream(mux, &stream, &stream_index);
    if (stream_result != ESP_MUXER_ERR_OK) {
        result = stream_result;
        goto done;
    }
    encoded = malloc(output_size);
    if (!encoded) {
        result = ESP_ERR_NO_MEM;
        goto done;
    }

    result = bsp_mic_record_begin(seconds * BSP_MIC_SAMPLE_RATE);
    if (result != ESP_OK) {
        goto done;
    }
    const unsigned frames = seconds * (1000 / FRAME_MS);
    bool frame_read_timed_out = false;
    while (frames_written < frames && (!frames_written || !audio_store_status().stopping)) {
        uint16_t level;
        result = read_frame(raw, pcm, &level);
        if (result != ESP_OK) {
            frame_read_timed_out = result == ESP_ERR_TIMEOUT;
            break;
        }
        esp_audio_enc_in_frame_t input = { .buffer = (uint8_t *)pcm, .len = sizeof(pcm) };
        esp_audio_enc_out_frame_t output = { .buffer = encoded, .len = output_size };
        if (esp_opus_enc_process(encoder, &input, &output) != ESP_AUDIO_ERR_OK || output.encoded_bytes == 0) {
            result = ESP_ERR_INVALID_RESPONSE;
            break;
        }
        esp_muxer_audio_packet_t packet = { .data = encoded, .len = output.encoded_bytes,
                                           .pts = frames_written * FRAME_MS };
        const esp_muxer_err_t packet_result = esp_muxer_add_audio_packet(mux, stream_index, &packet);
        if (packet_result != ESP_MUXER_ERR_OK || ferror(file)) {
            result = packet_result == ESP_MUXER_ERR_OK ? ESP_MUXER_ERR_WRITE_DATA : packet_result;
            break;
        }
        ++frames_written;
        xSemaphoreTake(lock, portMAX_DELAY);
        status.capture_level = level;
        capture_level_at = xTaskGetTickCount();
        if (frames_written == 1) {
            status.capturing = true;
            ++status.capture_sequence;
        }
        xSemaphoreGive(lock);
        if (frames_written == 1 && live_sink) {
            ogg.streaming = true;
            if (ogg.offset) {
                const size_t size = ogg.offset < sizeof(ogg.preamble) ? ogg.offset : sizeof(ogg.preamble);
                live_sink(ogg.id, 0, ogg.preamble, size);
            }
        }
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    status.capturing = false;
    status.capture_level = 0;
    status.stopping = true;
    xSemaphoreGive(lock);
    const esp_err_t mic_result = bsp_mic_record_end();
    const bool capture_interrupted = frame_read_timed_out || (result == ESP_OK && mic_result == ESP_ERR_INVALID_RESPONSE);
    if (frame_read_timed_out && mic_result == ESP_ERR_INVALID_RESPONSE) {
        // A failed capture stops producing PCM, so the consumer sees a timeout first.
        result = mic_result;
    } else if (result == ESP_OK) {
        // On a manual stop, the driver reports the unconsumed portion of the original capture as incomplete.
        if (mic_result != ESP_ERR_INVALID_SIZE || frames_written == frames) {
            result = mic_result;
        }
    }
    if (capture_interrupted && frames_written) {
        // The completed packets can still form a clip. Only a successful mux close and commit can publish it.
        *capture_error = result;
        result = ESP_OK;
    }

done:
    free(encoded);
    if (result == ESP_OK) {
        ogg.final_capacity = PAGE_BYTES + output_size + OGG_HEADER_BYTES + UINT8_MAX;
        ogg.final_page = malloc(ogg.final_capacity);
        if (!ogg.final_page) {
            result = ESP_ERR_NO_MEM;
        }
    }
    // Do not transmit an uncorrected tail while the muxer cleans up a failed capture.
    if (result != ESP_OK) {
        ogg.streaming = false;
    }
    const esp_muxer_err_t mux_result = esp_muxer_close(mux);
    esp_opus_enc_close(encoder);
    if (result == ESP_OK) {
        result = mux_result == ESP_MUXER_ERR_OK ? write_final_page(&ogg, (uint64_t)frames_written * FRAME_SAMPLES, tail)
                                                : mux_result;
    }
    free(ogg.final_page);
    return result;
}

static esp_err_t clip_write_error(void)
{
    return errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_MUXER_ERR_WRITE_DATA;
}

static esp_err_t write_clip_bytes(const char *path, const uint8_t *bytes, size_t size)
{
    errno = 0;
    FILE *file = fopen(path, "wb");
    if (!file) {
        return clip_write_error();
    }
    errno = 0;
    const esp_err_t result = fwrite(bytes, 1, size, file) == size ? ESP_OK : clip_write_error();
    errno = 0;
    if (fclose(file) != 0 && result != ESP_MUXER_ERR_WRITE_DATA) {
        return clip_write_error();
    }
    return result;
}

static esp_err_t save_clip_sidecar(const char *temp, const char *path, const uint8_t *bytes, size_t size)
{
    const esp_err_t result = write_clip_bytes(temp, bytes, size);
    if (result != ESP_OK) {
        return result;
    }
    return rename(temp, path) == 0 ? ESP_OK : ESP_MUXER_ERR_WRITE_DATA;
}

static void discard_recording_temps(void)
{
    unlink(TEMP_PATH);
    unlink(TEMP_METADATA_PATH);
    unlink(TEMP_COLOR_PATH);
}

static esp_err_t remove_recovery_file(const char *path)
{
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (unlink(path) == 0 || errno == ENOENT) {
            return ESP_OK;
        }
    }
    return ESP_MUXER_ERR_WRITE_DATA;
}

static esp_err_t read_exact_file(const char *path, uint8_t *bytes, size_t size)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    const bool complete = fread(bytes, 1, size, file) == size && fgetc(file) == EOF;
    const bool read_error = ferror(file);
    if (fclose(file) != 0 || read_error) {
        return ESP_FAIL;
    }
    return complete ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t save_marker(const char *path, const staged_clip_t *clip)
{
    const recording_request_t *active = &clip->recording;
    uint8_t bytes[COMMIT_BYTES] = { COMMIT_VERSION, active->has_color ? COMMIT_HAS_COLOR : 0, active->emotion };
    memcpy(bytes + 3, active->rgb, sizeof(active->rgb));
    write_le_u32(bytes + COMMIT_ID_OFFSET, active->id);
    write_le_u32(bytes + COMMIT_BYTES_OFFSET, clip->bytes);
    bytes[COMMIT_TAIL_SIZE_OFFSET] = clip->tail.size;
    bytes[COMMIT_TAIL_SIZE_OFFSET + 1] = clip->tail.size >> 8;
    write_le_u32(bytes + COMMIT_TAIL_CRC_OFFSET, clip->tail.crc);
    write_le_u32(bytes + COMMIT_CRC_OFFSET, ogg_crc32(bytes, COMMIT_CRC_OFFSET));
    esp_err_t failure = ESP_ERR_NO_MEM;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        const esp_err_t written = write_clip_bytes(path, bytes, sizeof(bytes));
        if (written == ESP_OK) {
            return ESP_OK;
        }
        if (written != ESP_ERR_NO_MEM) {
            failure = written;
        }
        uint8_t actual[COMMIT_BYTES];
        // A failed close can still leave the full marker on flash. Verify before reopening with truncation.
        const esp_err_t result = read_exact_file(path, actual, sizeof(actual));
        if (result == ESP_OK && memcmp(actual, bytes, sizeof(bytes)) == 0) {
            return ESP_OK;
        }
        if (result == ESP_FAIL) {
            return ESP_MUXER_ERR_WRITE_DATA;
        }
    }
    return failure;
}

static esp_err_t read_marker(const char *path, bool complete, staged_clip_t *clip)
{
    uint8_t bytes[COMMIT_BYTES];
    const esp_err_t result = read_exact_file(path, bytes, sizeof(bytes));
    if (result != ESP_OK) {
        return result;
    }
    if (bytes[0] != COMMIT_VERSION || bytes[1] > COMMIT_HAS_COLOR ||
        read_le_u32(bytes + COMMIT_CRC_OFFSET) != ogg_crc32(bytes, COMMIT_CRC_OFFSET)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *clip = (staged_clip_t){
        .recording = {
            .id = read_le_u32(bytes + COMMIT_ID_OFFSET), .emotion = bytes[2],
            .has_color = (bytes[1] & COMMIT_HAS_COLOR) != 0, .rgb = { bytes[3], bytes[4], bytes[5] },
        },
        .bytes = read_le_u32(bytes + COMMIT_BYTES_OFFSET),
        .tail = {
            .size = bytes[COMMIT_TAIL_SIZE_OFFSET] | (uint16_t)bytes[COMMIT_TAIL_SIZE_OFFSET + 1] << 8,
            .crc = read_le_u32(bytes + COMMIT_TAIL_CRC_OFFSET),
        },
    };
    const bool valid_size = complete ? clip->tail.size > OGG_HEADER_BYTES && clip->bytes > clip->tail.size &&
                                      clip->bytes <= INT32_MAX : !clip->bytes && !clip->tail.size && !clip->tail.crc;
    if (!clip->recording.id || !valid_size) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

typedef struct {
    ogg_tail_t footer;
    uint64_t granule;
    uint32_t serial, sequence;
    uint8_t flags;
    bool packet_ends;
} ogg_page_t;

static bool read_ogg_page(FILE *file, ogg_page_t *page, bool expect_opus_head)
{
    uint8_t header[OGG_HEADER_BYTES];
    if (fread(header, 1, sizeof(header), file) != sizeof(header) || memcmp(header, "OggS", 4) != 0 ||
        header[4] != 0 || (header[5] & ~(OGG_CONTINUED | OGG_BEGIN_STREAM | OGG_END_OF_STREAM))) {
        return false;
    }
    uint8_t buffer[UINT8_MAX];
    const size_t segments = header[OGG_HEADER_BYTES - 1];
    if (!segments || fread(buffer, 1, segments, file) != segments) {
        return false;
    }
    size_t payload = 0;
    for (size_t i = 0; i < segments; ++i) {
        payload += buffer[i];
    }
    if (expect_opus_head && payload < 19) {
        return false;
    }
    *page = (ogg_page_t){
        .footer = {.size = sizeof(header) + segments + payload, .crc = read_le_u32(header + OGG_CRC_OFFSET)},
        .granule = (uint64_t)read_le_u32(header + OGG_GRANULE_OFFSET + 4) << 32 |
                   read_le_u32(header + OGG_GRANULE_OFFSET),
        .serial = read_le_u32(header + OGG_SERIAL_OFFSET), .sequence = read_le_u32(header + OGG_SEQUENCE_OFFSET),
        .flags = header[5], .packet_ends = buffer[segments - 1] != UINT8_MAX,
    };
    memset(header + OGG_CRC_OFFSET, 0, sizeof(uint32_t));
    uint32_t crc = ogg_crc32(header, sizeof(header));
    crc = update_ogg_crc32(crc, buffer, segments);
    while (payload) {
        const size_t chunk = payload < sizeof(buffer) ? payload : sizeof(buffer);
        if (fread(buffer, 1, chunk, file) != chunk || (expect_opus_head && memcmp(buffer, "OpusHead", 8) != 0)) {
            return false;
        }
        expect_opus_head = false;
        crc = update_ogg_crc32(crc, buffer, chunk);
        payload -= chunk;
    }
    return crc == page->footer.crc;
}

static bool complete_ogg_page(const ogg_page_t *page)
{
    return (page->flags & OGG_END_OF_STREAM) && page->packet_ends && page->granule > 0 &&
           page->granule <= AUDIO_STORE_MAX_SECONDS * BSP_MIC_SAMPLE_RATE && page->granule % FRAME_SAMPLES == 0;
}

static bool read_ogg_tail(FILE *file, const ogg_tail_t *tail)
{
    ogg_page_t page;
    return read_ogg_page(file, &page, false) && complete_ogg_page(&page) &&
           page.footer.size == tail->size && page.footer.crc == tail->crc;
}

static bool scan_ogg_capture(FILE *file, uint32_t size, ogg_tail_t *tail)
{
    uint32_t offset = 0, serial = 0;
    bool continued = false;
    for (uint32_t sequence = 0; offset < size; ++sequence) {
        ogg_page_t page;
        if (!read_ogg_page(file, &page, sequence == 0) || page.sequence != sequence ||
            ((page.flags & OGG_BEGIN_STREAM) != 0) != (sequence == 0) ||
            ((page.flags & OGG_CONTINUED) != 0) != continued || page.footer.size > size - offset) {
            return false;
        }
        if (sequence == 0) {
            serial = page.serial;
        } else if (page.serial != serial) {
            return false;
        }
        offset += page.footer.size;
        if (page.flags & OGG_END_OF_STREAM) {
            *tail = page.footer;
            return sequence >= 2 && offset == size && complete_ogg_page(&page) && fgetc(file) == EOF;
        }
        continued = !page.packet_ends;
    }
    return false;
}

static esp_err_t recover_capture_footer(const char *path, staged_clip_t *clip)
{
    struct stat info;
    if (stat(path, &info) != 0) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    if (info.st_size <= 0 || (uint64_t)info.st_size > AUDIO_PARTITION_BYTES) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    FILE *file = fopen(path, "rb");
    if (!file) {
        return ESP_FAIL;
    }
    const bool complete = scan_ogg_capture(file, (uint32_t)info.st_size, &clip->tail);
    const bool read_error = ferror(file);
    if (fclose(file) != 0 || read_error) {
        return ESP_FAIL;
    }
    clip->bytes = (uint32_t)info.st_size;
    return complete ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t verify_staged_audio(const char *path, const staged_clip_t *clip)
{
    struct stat info;
    if (stat(path, &info) != 0) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    if ((uint64_t)info.st_size != clip->bytes) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    FILE *file = fopen(path, "rb");
    if (!file) {
        return ESP_FAIL;
    }
    uint8_t signature[4];
    const bool has_header = fread(signature, 1, sizeof(signature), file) == sizeof(signature) &&
                            memcmp(signature, "OggS", sizeof(signature)) == 0;
    const bool seek_failed = has_header && fseek(file, -(long)clip->tail.size, SEEK_END) != 0;
    const bool valid = has_header && !seek_failed && read_ogg_tail(file, &clip->tail);
    const bool read_error = ferror(file);
    if (fclose(file) != 0 || seek_failed || read_error) {
        return ESP_FAIL;
    }
    return valid ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t commit_clip(const char *staging, const recording_request_t *active, const ogg_tail_t *tail)
{
    char path[32];
    char meta_path[32];
    char rgb_path[32];
    struct stat info;
    clip_path(path, active->id);
    if (stat(path, &info) == 0 || errno != ENOENT) {
        return ESP_ERR_INVALID_STATE;
    }
    metadata_path(meta_path, active->id);
    color_path(rgb_path, active->id);
    if ((unlink(meta_path) != 0 && errno != ENOENT) || (unlink(rgb_path) != 0 && errno != ENOENT)) {
        return ESP_MUXER_ERR_WRITE_DATA;
    }

    // The last Ogg page locates the stored sample count and its CRC binds the sidecar to this clip.
    const uint8_t bytes[METADATA_BYTES] = {
        METADATA_VERSION, active->emotion, tail->size, tail->size >> 8,
        tail->crc, tail->crc >> 8, tail->crc >> 16, tail->crc >> 24,
    };
    esp_err_t saved = save_clip_sidecar(TEMP_METADATA_PATH, meta_path, bytes, sizeof(bytes));
    if (saved == ESP_OK && active->has_color) {
        uint8_t color[COLOR_BYTES];
        memcpy(color, bytes, sizeof(bytes));
        color[0] = COLOR_VERSION;
        memcpy(color + sizeof(bytes), active->rgb, sizeof(active->rgb));
        const uint32_t crc = ogg_crc32(color, COLOR_CRC_OFFSET);
        for (size_t i = 0; i < sizeof(crc); ++i) {
            color[COLOR_CRC_OFFSET + i] = crc >> (8 * i);
        }
        saved = save_clip_sidecar(TEMP_COLOR_PATH, rgb_path, color, sizeof(color));
    }
    // Publish last. Keep staging on failure so a boot can replay the commit.
    if (saved != ESP_OK) {
        return saved;
    }
    return rename(staging, path) == 0 ? ESP_OK : ESP_MUXER_ERR_WRITE_DATA;
}

static esp_err_t commit_clip_with_retry(const char *staging, const staged_clip_t *clip)
{
    esp_err_t result = commit_clip(staging, &clip->recording, &clip->tail);
    if (result != ESP_MUXER_ERR_WRITE_DATA && result != ESP_ERR_NO_MEM) {
        return result;
    }
    const bool first_no_space = result == ESP_ERR_NO_MEM;
    char path[32];
    struct stat info;
    clip_path(path, clip->recording.id);
    const bool can_retry = stat(path, &info) != 0 && errno == ENOENT && verify_staged_audio(staging, clip) == ESP_OK;
    if (can_retry) {
        result = commit_clip(staging, &clip->recording, &clip->tail);
    }
    if (result == ESP_ERR_NO_MEM && (!can_retry || !first_no_space)) {
        // Only a coherent pair of pre-rename ENOSPC failures can allow a reclamation retry.
        result = ESP_MUXER_ERR_WRITE_DATA;
    }
    // SPIFFS may report failure after moving the index. If both names survive, they may share one object.
    if (result == ESP_MUXER_ERR_WRITE_DATA && stat(staging, &info) != 0 && errno == ENOENT &&
        verify_staged_audio(path, clip) == ESP_OK) {
        return ESP_OK;
    }
    return result;
}

static bool same_recording(const recording_request_t *first, const recording_request_t *second)
{
    return first->id == second->id && first->emotion == second->emotion && first->has_color == second->has_color &&
           (!first->has_color || memcmp(first->rgb, second->rgb, sizeof(first->rgb)) == 0);
}

static esp_err_t verify_published_audio(const staged_clip_t *expected)
{
    char path[32];
    clip_path(path, expected->recording.id);
    staged_clip_t actual = {0};
    esp_err_t result = recover_capture_footer(path, &actual);
    if (result != ESP_OK) {
        return result;
    }
    if (actual.bytes != expected->bytes || actual.tail.size != expected->tail.size ||
        actual.tail.crc != expected->tail.crc) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    metadata_path(path, expected->recording.id);
    uint8_t base[METADATA_BYTES];
    result = read_exact_file(path, base, sizeof(base));
    if (result != ESP_OK) {
        return result;
    }
    const uint16_t tail_size = base[2] | (uint16_t)base[3] << 8;
    if (base[0] != METADATA_VERSION || base[1] != expected->recording.emotion ||
        tail_size != expected->tail.size || read_le_u32(base + 4) != expected->tail.crc) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (expected->recording.has_color) {
        audio_store_metadata_t metadata = {0};
        result = read_clip_color(expected->recording.id, base, &metadata);
        if (result != ESP_OK) {
            return result;
        }
        if (!metadata.has_color || memcmp(metadata.rgb, expected->recording.rgb, sizeof(metadata.rgb)) != 0) {
            return ESP_ERR_INVALID_RESPONSE;
        }
    }
    return ESP_OK;
}

static esp_err_t commit_published_fingerprint(const staged_clip_t *clip)
{
    esp_err_t result = save_clip_fingerprint(clip);
    if (result == ESP_FAIL || result == ESP_MUXER_ERR_WRITE_DATA) {
        // The published clip is already visible. Retry its sidecar without publishing or counting it twice.
        const esp_err_t verified = verify_published_audio(clip);
        result = verified == ESP_OK ? save_clip_fingerprint(clip) : verified;
    }
    return result;
}

static esp_err_t finish_recovered_fingerprint(const staged_clip_t *clip, bool *keep_final_marker)
{
    const esp_err_t result = commit_published_fingerprint(clip);
    if (result == ESP_ERR_NO_MEM) {
        // Preserve the verified clip and its retry marker while the user frees space.
        *keep_final_marker = true;
        return ESP_OK;
    }
    return result;
}

static esp_err_t recover_published_fingerprint(const staged_clip_t *clip, uint32_t high_water, esp_err_t sequence_result,
                                                bool *keep_final_marker)
{
    struct stat info;
    if (stat(CAPTURE_PATH, &info) == 0) {
        // The modern staging recovery owns this name, including ambiguous dual-name cases.
        return ESP_OK;
    }
    if (errno != ENOENT) {
        return ESP_FAIL;
    }
    if (clip->recording.id <= high_water) {
        return ESP_OK;
    }
    staged_clip_t intent;
    esp_err_t result = read_marker(CAPTURE_INTENT_PATH, false, &intent);
    if (result == ESP_ERR_INVALID_RESPONSE ||
        (result == ESP_OK && !same_recording(&clip->recording, &intent.recording))) {
        return ESP_OK;
    }
    if (result != ESP_OK && result != ESP_ERR_NOT_FOUND) {
        return result;
    }
    result = verify_published_audio(clip);
    if (result == ESP_ERR_NOT_FOUND || result == ESP_ERR_INVALID_RESPONSE) {
        // This marker does not prove the identity of an existing published recording.
        return ESP_OK;
    }
    if (result != ESP_OK) {
        return result;
    }
    if (sequence_result != ESP_OK) {
        // Keep the evidence for a later boot while the existing sequence protection controls writes.
        *keep_final_marker = true;
        return ESP_OK;
    }
    return finish_recovered_fingerprint(clip, keep_final_marker);
}

static esp_err_t recover_staged_clip(uint32_t high_water, esp_err_t sequence_result, bool *keep_final_marker)
{
    staged_clip_t clip;
    esp_err_t result = read_marker(TEMP_COMMIT_PATH, true, &clip);
    if (result == ESP_ERR_NOT_FOUND || result == ESP_ERR_INVALID_RESPONSE) {
        return ESP_OK;
    }
    if (result != ESP_OK) {
        return result;
    }
    result = verify_staged_audio(TEMP_PATH, &clip);
    if (result == ESP_ERR_NOT_FOUND) {
        return recover_published_fingerprint(&clip, high_water, sequence_result, keep_final_marker);
    }
    if (result == ESP_ERR_INVALID_RESPONSE) {
        return ESP_OK;
    }
    if (result != ESP_OK) {
        return result;
    }
    char path[32];
    clip_path(path, clip.recording.id);
    result = verify_staged_audio(path, &clip);
    if (result == ESP_OK) {
        // A power cut inside SPIFFS rename can expose two names for one object.
        ESP_LOGW(TAG, "Both staging and destination match recording %" PRIu32, clip.recording.id);
        return ESP_ERR_INVALID_STATE;
    }
    if (result == ESP_ERR_INVALID_RESPONSE) {
        // An obsolete marker cannot replace an existing clip.
        return ESP_OK;
    }
    if (result != ESP_ERR_NOT_FOUND) {
        return result;
    }
    result = commit_clip_with_retry(TEMP_PATH, &clip);
    if (result == ESP_OK) {
        result = verify_published_audio(&clip);
    }
    if (result == ESP_OK) {
        result = finish_recovered_fingerprint(&clip, keep_final_marker);
        ESP_LOGI(TAG, "Recovered recording %" PRIu32, clip.recording.id);
    }
    return result;
}

static esp_err_t publish_capture(const staged_clip_t *clip, bool *published)
{
    esp_err_t result = save_marker(TEMP_COMMIT_PATH, clip);
    if (result == ESP_OK) {
        result = commit_clip_with_retry(CAPTURE_PATH, clip);
    }
    if (result != ESP_OK) {
        return result;
    }
    *published = true;
    result = commit_published_fingerprint(clip);
    if (result != ESP_OK && result != ESP_ERR_NO_MEM) {
        return result;
    }
    const esp_err_t intent_result = remove_recovery_file(CAPTURE_INTENT_PATH);
    return intent_result == ESP_OK && result == ESP_OK ? remove_recovery_file(TEMP_COMMIT_PATH) : intent_result;
}

static esp_err_t validate_capture_identity(uint32_t high_water, esp_err_t sequence_result, uint32_t expected_id,
                                           staged_clip_t *clip)
{
    esp_err_t result = read_marker(CAPTURE_INTENT_PATH, false, clip);
    if (result != ESP_OK) {
        return result;
    }
    const uint32_t id = clip->recording.id;
    if (sequence_result != ESP_OK || id <= high_water || (expected_id && id != expected_id)) {
        return sequence_result != ESP_OK ? sequence_result : ESP_ERR_INVALID_STATE;
    }
    uint32_t latest;
    result = newest_other_clip(0, &latest);
    if (result != ESP_OK) {
        return result;
    }
    if (id <= latest) {
        // An interrupted rename may leave two names. A downgrade may also have used and then removed this ID.
        return ESP_ERR_INVALID_STATE;
    }
    char path[32];
    struct stat info;
    clip_path(path, id);
    if (stat(path, &info) == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    return errno == ENOENT ? ESP_OK : ESP_FAIL;
}

static esp_err_t recover_capture(uint32_t high_water, esp_err_t sequence_result, uint32_t expected_id,
                                 uint32_t *blocked_id)
{
    *blocked_id = 0;
    struct stat info;
    if (stat(CAPTURE_PATH, &info) != 0) {
        if (errno == ENOENT && !expected_id) {
            return remove_recovery_file(CAPTURE_INTENT_PATH);
        }
        return ESP_FAIL;
    }
    staged_clip_t clip;
    esp_err_t result = validate_capture_identity(high_water, sequence_result, expected_id, &clip);
    if (result != ESP_OK) {
        return result;
    }
    result = recover_capture_footer(CAPTURE_PATH, &clip);
    if (result == ESP_ERR_INVALID_RESPONSE && !expected_id) {
        // No complete EOS survived. This is a fresh capture with a validated identity and no catalog entry.
        result = remove_recovery_file(CAPTURE_PATH);
        if (result == ESP_OK) {
            result = remove_recovery_file(CAPTURE_INTENT_PATH);
        }
        return result;
    }
    if (result != ESP_OK) {
        return result;
    }
    bool published = false;
    result = publish_capture(&clip, &published);
    if (published) {
        ESP_LOGI(TAG, "Recovered recording %" PRIu32, clip.recording.id);
    } else if (result == ESP_ERR_NO_MEM) {
        *blocked_id = clip.recording.id;
    }
    return result;
}

static esp_err_t verify_finished_capture(const staged_clip_t *expected, staged_clip_t *saved)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    const uint32_t high_water = deleted_id;
    const esp_err_t sequence_result = sequence_error;
    xSemaphoreGive(lock);

    esp_err_t result = validate_capture_identity(high_water, sequence_result, expected->recording.id, saved);
    if (result == ESP_OK) {
        result = recover_capture_footer(CAPTURE_PATH, saved);
    }
    if (result != ESP_OK) {
        return result;
    }
    if ((expected->bytes && saved->bytes != expected->bytes) || saved->tail.size != expected->tail.size ||
        saved->tail.crc != expected->tail.crc || !same_recording(&saved->recording, &expected->recording)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

static bool retryable_capture_io(esp_err_t result)
{
    return result == ESP_FAIL || result == ESP_MUXER_ERR_WRITE_DATA;
}

// The recorder keeps its write reservation. Let readers use existing clips between attempts.
// Enter and return with clip_files_lock held.
static esp_err_t retry_finished_capture(const staged_clip_t *expected, esp_err_t initial_error, bool *published)
{
    const uint16_t delays_ms[] = {500, 1500};
    for (unsigned attempt = 0; attempt < sizeof(delays_ms) / sizeof(delays_ms[0]); ++attempt) {
        xSemaphoreGive(clip_files_lock);
        vTaskDelay(pdMS_TO_TICKS(delays_ms[attempt]));
        xSemaphoreTake(clip_files_lock, portMAX_DELAY);

        staged_clip_t saved;
        esp_err_t result = verify_finished_capture(expected, &saved);
        if (result == ESP_OK) {
            result = publish_capture(&saved, published);
            if (*published) {
                ESP_LOGI(TAG, "Recovered recording %" PRIu32 " during save", saved.recording.id);
                return result;
            }
        }
        if (!retryable_capture_io(result)) {
            break;
        }
    }
    // A new ENOSPC result cannot make the original ambiguous failure eligible for deletion.
    return initial_error;
}

static void recorder(void *arg)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    staged_clip_t clip = {.recording = request};
    xSemaphoreGive(lock);

    struct stat info;
    const bool new_capture = stat(CAPTURE_PATH, &info) != 0 && errno == ENOENT &&
                             stat(CAPTURE_INTENT_PATH, &info) != 0 && errno == ENOENT;
    // Keep the clip identity recoverable even if power is cut before the final marker can be written.
    esp_err_t result = new_capture ? save_marker(CAPTURE_INTENT_PATH, &clip) : ESP_ERR_INVALID_STATE;
    esp_err_t capture_error = ESP_OK;
    bool recovery_needed = !new_capture;
    bool finalized = false;
    if (result == ESP_OK) {
        FILE *file = fopen(CAPTURE_PATH, "wb");
        result = ESP_MUXER_ERR_WRITE_DATA;
        if (file) {
            result = encode_clip(file, &clip.recording, &clip.tail, &capture_error);
            const bool closed = fclose(file) == 0;
            if (result == ESP_OK) {
                // Never discard a finalized capture because a later filesystem operation reported an error.
                recovery_needed = true;
                finalized = true;
                if (stat(CAPTURE_PATH, &info) == 0 && info.st_size > clip.tail.size &&
                    (uint64_t)info.st_size <= AUDIO_PARTITION_BYTES) {
                    clip.bytes = (uint32_t)info.st_size;
                    if (!closed) {
                        result = verify_staged_audio(CAPTURE_PATH, &clip);
                    }
                } else {
                    result = ESP_MUXER_ERR_WRITE_DATA;
                }
            }
        }
    }

    // The catalog and recorder status change together when a clip is published.
    xSemaphoreTake(clip_files_lock, portMAX_DELAY);
    bool published = false;
    uint32_t blocked_id = 0;
    if (result == ESP_OK) {
        result = publish_capture(&clip, &published);
        recovery_needed = !published;
        if (recovery_needed && result == ESP_ERR_NO_MEM) {
            staged_clip_t saved;
            if (verify_finished_capture(&clip, &saved) == ESP_OK) {
                blocked_id = clip.recording.id;
            } else {
                result = ESP_MUXER_ERR_WRITE_DATA;
            }
        }
    }
    if (finalized && recovery_needed && retryable_capture_io(result)) {
        result = retry_finished_capture(&clip, result, &published);
        recovery_needed = !published;
    }
    bool pending_recovery = recovery_needed || (published && result != ESP_OK);
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "Recording failed: %s", esp_err_to_name(result));
        if (!recovery_needed && !published) {
            const esp_err_t remove_capture = remove_recovery_file(CAPTURE_PATH);
            if (remove_capture != ESP_OK) {
                pending_recovery = true;
            } else {
                pending_recovery = remove_recovery_file(CAPTURE_INTENT_PATH) != ESP_OK;
            }
        }
    } else if (capture_error != ESP_OK) {
        ESP_LOGW(TAG, "Saved a partial recording after capture failed: %s", esp_err_to_name(capture_error));
    }

    xSemaphoreTake(lock, portMAX_DELAY);
    if (published) {
        status.latest_id = clip.recording.id;
        ++status.count;
    }
    status.free_bytes = free_bytes();
    status.last_error = result == ESP_OK ? capture_error : result;
    status.recording = false;
    status.stopping = false;
    recovery_pending = pending_recovery;
    space_blocked_capture_id = blocked_id;
    xSemaphoreGive(lock);
    xSemaphoreGive(clip_files_lock);
    vTaskDelete(NULL);
}

// The caller holds lock.
static uint32_t clip_id_high_water(void)
{
    return status.latest_id > deleted_id ? status.latest_id : deleted_id;
}

static esp_err_t start_recording(unsigned seconds, bool fit_available, uint8_t emotion, const uint8_t rgb[3])
{
    // A catalog scan holds this lock. Reserve capture before releasing it, so a scan cannot
    // race the subsequent staging writes and SPIFFS garbage collection.
    xSemaphoreTake(clip_files_lock, portMAX_DELAY);
    xSemaphoreTake(lock, portMAX_DELAY);
    if (status.usb_capture) {
        xSemaphoreGive(lock);
        xSemaphoreGive(clip_files_lock);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t result = ESP_OK;
    const uint32_t high_water = clip_id_high_water();
    const unsigned available_seconds = status.free_bytes / SPACE_PER_SECOND;
    if (fit_available && seconds > available_seconds) {
        seconds = available_seconds;
    }
    if (!status.ready || mounting || status.recording || update_reserved || recovery_pending) {
        result = ESP_ERR_INVALID_STATE;
    } else if (sequence_error != ESP_OK) {
        result = sequence_error;
    } else if (!seconds || seconds > available_seconds) {
        result = ESP_ERR_NO_MEM;
    } else if (high_water == UINT32_MAX) {
        result = ESP_ERR_INVALID_STATE;
    } else {
        request = (recording_request_t){
            .seconds = seconds, .id = high_water + 1, .emotion = emotion, .has_color = rgb != NULL,
        };
        if (rgb) {
            memcpy(request.rgb, rgb, sizeof(request.rgb));
        }
        status.recording = true;
    }
    if (status.ready && !mounting && !update_reserved && !recovery_pending && (!status.recording || result == ESP_OK)) {
        // A rejected request must retain the reason storage is unavailable or in recovery.
        status.last_error = result;
    }
    xSemaphoreGive(lock);
    xSemaphoreGive(clip_files_lock);
    if (result != ESP_OK) {
        return result;
    }
    if (xTaskCreate(recorder, "audio_record", 32768, NULL, 4, NULL) == pdPASS) {
        return ESP_OK;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    status.recording = false;
    status.stopping = false;
    status.last_error = ESP_ERR_NO_MEM;
    xSemaphoreGive(lock);
    return ESP_ERR_NO_MEM;
}

esp_err_t audio_store_record_with_color(unsigned seconds, uint8_t emotion, const uint8_t rgb[3])
{
    if (seconds == 0 || seconds > AUDIO_STORE_MAX_SECONDS) {
        return ESP_ERR_INVALID_ARG;
    }
    return start_recording(seconds, false, emotion, rgb);
}

esp_err_t audio_store_record(unsigned seconds, uint8_t emotion)
{
    return audio_store_record_with_color(seconds, emotion, NULL);
}

esp_err_t audio_store_record_available(uint8_t emotion, const uint8_t rgb[3])
{
    return start_recording(AUDIO_STORE_MAX_SECONDS, true, emotion, rgb);
}

esp_err_t audio_store_stop(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    const bool recording = status.recording;
    if (recording) {
        status.stopping = true;
    }
    xSemaphoreGive(lock);
    return recording ? ESP_OK : ESP_ERR_INVALID_STATE;
}

// The caller holds the store lock. A paused recovery has no in-flight writes.
static bool can_reserve_store_io(void)
{
    return !update_reserved && !mounting && !writing_receipt && !publishing_recovery &&
           !status.recording && !status.stopping && !status.usb_capture;
}

bool audio_store_reserve_usb_capture(void)
{
    // Deletion holds the store lock during flash writes. Decline immediately in that case.
    if (xSemaphoreTake(lock, 0) != pdTRUE) {
        return false;
    }
    const bool available = can_reserve_store_io();
    if (available) {
        status.usb_capture = true;
    }
    xSemaphoreGive(lock);
    return available;
}

void audio_store_release_usb_capture(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    status.usb_capture = false;
    xSemaphoreGive(lock);
}

bool audio_store_reserve_update(void)
{
    // A deletion holds the store lock across the file changes. OTA should decline without waiting for it.
    if (xSemaphoreTake(lock, 0) != pdTRUE) {
        return false;
    }
    const bool available = can_reserve_store_io();
    if (available) {
        update_reserved = true;
    }
    xSemaphoreGive(lock);
    return available;
}

void audio_store_release_update(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    update_reserved = false;
    xSemaphoreGive(lock);
}

audio_store_status_t audio_store_status(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    audio_store_status_t current = status;
    if (current.capturing && xTaskGetTickCount() - capture_level_at > pdMS_TO_TICKS(CAPTURE_LEVEL_MAX_AGE_MS)) {
        current.capture_level = 0;
    }
    if (update_reserved) {
        current.mode = AUDIO_STORE_OTA_RESERVED;
        current.protection_error = !status.ready || recovery_pending ? status.last_error : sequence_error;
    } else if (publishing_recovery) {
        current.mode = AUDIO_STORE_RECLAIM_PUBLISHING;
        current.protection_error = status.last_error;
    } else if (recovery_pending) {
        current.mode = space_blocked_capture_id ? AUDIO_STORE_RECLAIM_ONLY : AUDIO_STORE_RECOVERY_READ_ONLY;
        current.protection_error = status.last_error;
        current.reclaim_before_id = space_blocked_capture_id;
    } else if (sequence_error != ESP_OK) {
        current.mode = AUDIO_STORE_SEQUENCE_PROTECTED;
        current.protection_error = sequence_error;
    } else if (clip_id_high_water() == UINT32_MAX) {
        current.mode = AUDIO_STORE_IDS_EXHAUSTED;
        current.protection_error = ESP_ERR_INVALID_STATE;
    }
    xSemaphoreGive(lock);
    return current;
}

static esp_err_t clip_list_size(audio_store_clip_t *clip)
{
    char path[32];
    struct stat info;
    clip_path(path, clip->id);
    if (stat(path, &info) != 0) {
        return ESP_FAIL;
    }
    clip->bytes = info.st_size;
    return ESP_OK;
}

static esp_err_t list_clips(unsigned skip, audio_store_clip_t *clips, size_t max, size_t *count)
{
    if (!audio_store_status().ready) {
        return ESP_ERR_INVALID_STATE;
    }
    DIR *dir = opendir(STORE_PATH);
    if (!dir) {
        return ESP_ERR_INVALID_STATE;
    }
    *count = 0;
    size_t listed = 0;
    while (listed < max) {
        struct dirent *entry = read_catalog_entry(dir);
        if (!entry) {
            break;
        }
        const uint32_t id = file_id(entry->d_name, ".opus");
        if (id == 0) {
            continue;
        }
        if (skip != 0) {
            --skip;
            continue;
        }
        clips[listed].id = id;
        if (clip_list_size(&clips[listed]) != ESP_OK) {
            closedir(dir);
            return ESP_FAIL;
        }
        ++listed;
    }
    const esp_err_t result = finish_catalog_scan(dir, listed < max);
    if (result == ESP_OK) {
        *count = listed;
    }
    return result;
}

esp_err_t audio_store_list(unsigned skip, audio_store_clip_t *clips, size_t max, size_t *count)
{
    xSemaphoreTake(clip_files_lock, portMAX_DELAY);
    const esp_err_t result = list_clips(skip, clips, max, count);
    xSemaphoreGive(clip_files_lock);
    return result;
}

static esp_err_t list_clips_after(uint32_t after_id, audio_store_clip_t *clips, size_t max, size_t *count)
{
    *count = 0;
    const audio_store_status_t current = audio_store_status();
    if (!current.ready || current.recording) {
        return ESP_ERR_INVALID_STATE;
    }
    if (max == 0 || after_id == UINT32_MAX) {
        return ESP_OK;
    }
    DIR *dir = opendir(STORE_PATH);
    if (!dir) {
        return ESP_ERR_INVALID_STATE;
    }

    // SPIFFS enumerates by physical page. Keep only the smallest IDs that fit this reply.
    size_t listed = 0;
    for (struct dirent *entry = read_catalog_entry(dir); entry; entry = read_catalog_entry(dir)) {
        const uint32_t id = file_id(entry->d_name, ".opus");
        if (id <= after_id || (listed == max && id >= clips[listed - 1].id)) {
            continue;
        }
        size_t index = listed;
        while (index > 0 && clips[index - 1].id > id) {
            --index;
        }
        if (index > 0 && clips[index - 1].id == id) {
            continue;
        }
        if (listed < max) {
            ++listed;
        }
        memmove(clips + index + 1, clips + index, (listed - index - 1) * sizeof(*clips));
        clips[index] = (audio_store_clip_t){ .id = id };
    }
    const esp_err_t result = finish_catalog_scan(dir, true);
    if (result != ESP_OK) {
        return result;
    }
    for (size_t i = 0; i < listed; ++i) {
        if (clip_list_size(&clips[i]) != ESP_OK) {
            return ESP_FAIL;
        }
    }
    *count = listed;
    return ESP_OK;
}

esp_err_t audio_store_list_after(uint32_t after_id, audio_store_clip_t *clips, size_t max, size_t *count)
{
    if (!count || (max != 0 && !clips)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(clip_files_lock, portMAX_DELAY);
    const esp_err_t result = list_clips_after(after_id, clips, max, count);
    xSemaphoreGive(clip_files_lock);
    return result;
}

static esp_err_t read_clip_color(uint32_t id, const uint8_t base[METADATA_BYTES], audio_store_metadata_t *metadata)
{
    char path[32];
    color_path(path, id);
    FILE *file = fopen(path, "rb");
    if (!file) {
        return errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    uint8_t bytes[COLOR_BYTES];
    const bool complete = fread(bytes, 1, sizeof(bytes), file) == sizeof(bytes) && fgetc(file) == EOF;
    const bool read_error = ferror(file);
    if (fclose(file) != 0 || read_error) {
        return ESP_FAIL;
    }
    // The primary metadata has already been verified against the file's final page.
    if (complete && bytes[0] == COLOR_VERSION && memcmp(bytes + 1, base + 1, METADATA_BYTES - 1) == 0 &&
        read_le_u32(bytes + COLOR_CRC_OFFSET) == ogg_crc32(bytes, COLOR_CRC_OFFSET)) {
        memcpy(metadata->rgb, bytes + METADATA_BYTES, sizeof(metadata->rgb));
        metadata->has_color = true;
    }
    return ESP_OK;
}

static esp_err_t read_clip_metadata(uint32_t id, bool include_color, audio_store_metadata_t *metadata)
{
    if (!metadata || id == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const audio_store_status_t current = audio_store_status();
    if (!current.ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (id > current.latest_id) {
        return ESP_ERR_NOT_FOUND;
    }

    char path[32];
    metadata_path(path, id);
    FILE *file = fopen(path, "rb");
    if (!file) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    uint8_t bytes[METADATA_BYTES];
    const bool complete = fread(bytes, 1, sizeof(bytes), file) == sizeof(bytes) && fgetc(file) == EOF;
    const bool metadata_read_error = ferror(file);
    if (fclose(file) != 0 || metadata_read_error) {
        return ESP_FAIL;
    }
    if (!complete || bytes[0] != METADATA_VERSION) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const uint16_t tail_size = bytes[2] | (uint16_t)bytes[3] << 8;
    if (tail_size < OGG_HEADER_BYTES) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    clip_path(path, id);
    struct stat info;
    if (stat(path, &info) != 0) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    if (info.st_size < tail_size) {
        return ESP_ERR_NOT_FOUND;
    }
    file = fopen(path, "rb");
    if (!file) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    uint8_t header[OGG_HEADER_BYTES];
    const bool read_footer = fseek(file, -(long)tail_size, SEEK_END) == 0 &&
                             fread(header, 1, sizeof(header), file) == sizeof(header);
    const bool footer_read_error = ferror(file);
    if (fclose(file) != 0 || !read_footer || footer_read_error) {
        return ESP_FAIL;
    }
    if (memcmp(header, "OggS", 4) != 0 || !(header[5] & OGG_END_OF_STREAM) ||
        read_le_u32(header + OGG_CRC_OFFSET) != read_le_u32(bytes + 4)) {
        return ESP_ERR_NOT_FOUND;
    }
    const uint32_t samples = read_le_u32(header + OGG_GRANULE_OFFSET);
    if (samples == 0 || samples > MAX_SAVED_CLIP_SECONDS * BSP_MIC_SAMPLE_RATE || samples % FRAME_SAMPLES != 0 ||
        read_le_u32(header + OGG_GRANULE_OFFSET + sizeof(samples)) != 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *metadata = (audio_store_metadata_t){ .sample_count = samples, .emotion = bytes[1] };
    return include_color ? read_clip_color(id, bytes, metadata) : ESP_OK;
}

esp_err_t audio_store_metadata(uint32_t id, bool include_color, audio_store_metadata_t *metadata)
{
    xSemaphoreTake(clip_files_lock, portMAX_DELAY);
    const esp_err_t result = read_clip_metadata(id, include_color, metadata);
    xSemaphoreGive(clip_files_lock);
    return result;
}

static esp_err_t read_clip(uint32_t id, uint32_t offset, uint8_t *data, size_t capacity, size_t *count)
{
    if (!audio_store_status().ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (id == 0 || offset > INT32_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[32];
    clip_path(path, id);
    FILE *file = fopen(path, "rb");
    if (!file) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    esp_err_t result = ESP_FAIL;
    if (fseek(file, offset, SEEK_SET) == 0) {
        *count = fread(data, 1, capacity, file);
        result = ferror(file) ? ESP_FAIL : ESP_OK;
    }
    fclose(file);
    return result;
}

esp_err_t audio_store_read(uint32_t id, uint32_t offset, uint8_t *data, size_t capacity, size_t *count)
{
    // A SPIFFS unlink may invalidate open file descriptors. Finish the block before allowing deletion.
    xSemaphoreTake(clip_files_lock, portMAX_DELAY);
    const esp_err_t result = read_clip(id, offset, data, capacity, count);
    xSemaphoreGive(clip_files_lock);
    return result;
}

static esp_err_t audio_file_stamp(FILE *file, uint8_t stamp[SYNC_STAMP_BYTES])
{
    // Bind small sidecars to the immutable file size, Ogg stream header and final payload.
    if (fseek(file, 0, SEEK_END) != 0) {
        return ESP_FAIL;
    }
    const long length = ftell(file);
    if (length >= 0 && length < OGG_HEADER_BYTES + SYNC_TAIL_BYTES) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    uint8_t *header = stamp + SYNC_PREFIX_BYTES;
    if (length < 0 || fseek(file, 0, SEEK_SET) != 0 || fread(header, 1, SYNC_HEADER_BYTES, file) != SYNC_HEADER_BYTES ||
        fseek(file, -SYNC_TAIL_BYTES, SEEK_END) != 0 ||
        fread(header + SYNC_HEADER_BYTES, 1, SYNC_TAIL_BYTES, file) != SYNC_TAIL_BYTES) {
        return ESP_FAIL;
    }
    stamp[0] = SYNC_VERSION;
    write_le_u32(stamp + 1, length);
    return memcmp(header, "OggS", 4) == 0 ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t clip_sync_stamp(uint32_t id, uint8_t stamp[SYNC_STAMP_BYTES])
{
    const audio_store_status_t current = audio_store_status();
    if (!current.ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (id > current.latest_id) {
        return ESP_ERR_NOT_FOUND;
    }
    char path[32];
    clip_path(path, id);
    FILE *file = fopen(path, "rb");
    if (!file) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    const esp_err_t result = audio_file_stamp(file, stamp);
    fclose(file);
    return result;
}

static bool hash_clip(FILE *file, uint32_t bytes, uint8_t digest[AUDIO_STORE_SHA256_BYTES])
{
    if (fseek(file, 0, SEEK_SET) != 0) {
        return false;
    }
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    bool hashed = mbedtls_sha256_starts(&sha, 0) == 0;
    uint8_t block[512];
    while (hashed && bytes) {
        const size_t size = bytes < sizeof(block) ? bytes : sizeof(block);
        hashed = fread(block, 1, size, file) == size && mbedtls_sha256_update(&sha, block, size) == 0;
        bytes -= size;
    }
    hashed = hashed && fgetc(file) == EOF && !ferror(file) && mbedtls_sha256_finish(&sha, digest) == 0;
    mbedtls_sha256_free(&sha);
    return hashed;
}

static bool valid_fingerprint_record(const uint8_t record[FINGERPRINT_BYTES], uint32_t id)
{
    return record[0] == FINGERPRINT_VERSION && read_le_u32(record + FINGERPRINT_ID_OFFSET) == id &&
           read_le_u32(record + FINGERPRINT_CRC_OFFSET) == ogg_crc32(record, FINGERPRINT_CRC_OFFSET);
}

static esp_err_t save_clip_fingerprint(const staged_clip_t *clip)
{
    const uint32_t id = clip->recording.id;
    char path[32];
    clip_path(path, id);
    FILE *file = fopen(path, "rb");
    if (!file) {
        return ESP_FAIL;
    }
    uint8_t record[FINGERPRINT_BYTES] = { FINGERPRINT_VERSION };
    uint8_t *stamp = record + FINGERPRINT_STAMP_OFFSET;
    const bool hashed = audio_file_stamp(file, stamp) == ESP_OK && read_le_u32(stamp + 1) == clip->bytes &&
                        hash_clip(file, clip->bytes, record + FINGERPRINT_SHA_OFFSET);
    const bool closed = fclose(file) == 0;
    if (!hashed || !closed) {
        ESP_LOGW(TAG, "Could not hash recording %" PRIu32, id);
        return ESP_FAIL;
    }
    write_le_u32(record + FINGERPRINT_ID_OFFSET, id);
    write_le_u32(record + FINGERPRINT_CRC_OFFSET, ogg_crc32(record, FINGERPRINT_CRC_OFFSET));
    fingerprint_path(path, id);
    uint8_t existing[FINGERPRINT_BYTES];
    esp_err_t result = read_exact_file(path, existing, sizeof(existing));
    if (result != ESP_OK && result != ESP_ERR_NOT_FOUND && result != ESP_ERR_INVALID_RESPONSE) {
        return result;
    }
    const bool replace = result != ESP_ERR_NOT_FOUND;
    struct stat info;
    if (replace && (stat(TEMP_FINGERPRINT_PATH, &info) == 0 || errno != ENOENT)) {
        // A torn SPIFFS rename may leave both names pointing at the same object.
        return ESP_MUXER_ERR_WRITE_DATA;
    }
    if (result == ESP_OK && valid_fingerprint_record(existing, id) &&
        memcmp(existing + FINGERPRINT_STAMP_OFFSET, stamp, SYNC_STAMP_BYTES) == 0) {
        // A valid record for these file boundaries predates recovery. Keep its digest if the content disagrees.
        return memcmp(existing + FINGERPRINT_SHA_OFFSET, record + FINGERPRINT_SHA_OFFSET,
                      AUDIO_STORE_SHA256_BYTES) == 0 ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
    }
    result = write_clip_bytes(TEMP_FINGERPRINT_PATH, record, sizeof(record));
    if (result == ESP_OK) {
        // SPIFFS will not rename over an existing file. Keep it until the replacement is complete.
        if (replace && unlink(path) != 0 && errno != ENOENT) {
            result = ESP_MUXER_ERR_WRITE_DATA;
        } else if (rename(TEMP_FINGERPRINT_PATH, path) != 0) {
            if (stat(TEMP_FINGERPRINT_PATH, &info) != 0 && errno == ENOENT &&
                read_exact_file(path, existing, sizeof(existing)) == ESP_OK &&
                memcmp(existing, record, sizeof(record)) == 0) {
                return ESP_OK;
            }
            if (stat(path, &info) == 0 || errno != ENOENT) {
                return ESP_MUXER_ERR_WRITE_DATA;
            }
            result = ESP_MUXER_ERR_WRITE_DATA;
        }
    }
    if (result != ESP_OK) {
        unlink(TEMP_FINGERPRINT_PATH);
        ESP_LOGW(TAG, "Could not store fingerprint for recording %" PRIu32, id);
    }
    return result;
}

static esp_err_t read_clip_fingerprint(uint32_t id, uint32_t *bytes, uint8_t digest[AUDIO_STORE_SHA256_BYTES])
{
    const audio_store_status_t current = audio_store_status();
    if (!current.ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (id > current.latest_id) {
        return ESP_ERR_NOT_FOUND;
    }
    char path[32];
    fingerprint_path(path, id);
    uint8_t record[FINGERPRINT_BYTES];
    esp_err_t result = read_exact_file(path, record, sizeof(record));
    if (result != ESP_OK) {
        return result == ESP_ERR_INVALID_RESPONSE ? ESP_ERR_NOT_FOUND : result;
    }
    if (!valid_fingerprint_record(record, id)) {
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t stamp[SYNC_STAMP_BYTES];
    result = clip_sync_stamp(id, stamp);
    if (result == ESP_ERR_INVALID_RESPONSE) {
        return ESP_ERR_NOT_FOUND;
    }
    if (result != ESP_OK) {
        return result;
    }
    if (memcmp(record + FINGERPRINT_STAMP_OFFSET, stamp, sizeof(stamp)) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    *bytes = read_le_u32(stamp + 1);
    memcpy(digest, record + FINGERPRINT_SHA_OFFSET, AUDIO_STORE_SHA256_BYTES);
    return ESP_OK;
}

esp_err_t audio_store_fingerprint(uint32_t id, uint32_t *bytes, uint8_t digest[AUDIO_STORE_SHA256_BYTES])
{
    if (id == 0 || !bytes || !digest) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!clip_files_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(clip_files_lock, portMAX_DELAY);
    const esp_err_t result = read_clip_fingerprint(id, bytes, digest);
    xSemaphoreGive(clip_files_lock);
    return result;
}

static esp_err_t sync_marker_matches(const char *path, const uint8_t stamp[SYNC_STAMP_BYTES], bool *matches)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        if (errno == ENOENT) {
            *matches = false;
            return ESP_OK;
        }
        return ESP_FAIL;
    }
    uint8_t saved[SYNC_STAMP_BYTES];
    const bool complete = fread(saved, 1, sizeof(saved), file) == sizeof(saved) && fgetc(file) == EOF;
    const bool failed = ferror(file);
    if (fclose(file) != 0 || failed) {
        return ESP_FAIL;
    }
    *matches = complete && memcmp(saved, stamp, sizeof(saved)) == 0;
    return ESP_OK;
}

static esp_err_t clip_sync_state(uint32_t id, bool *synced)
{
    uint8_t stamp[SYNC_STAMP_BYTES];
    const esp_err_t result = clip_sync_stamp(id, stamp);
    if (result != ESP_OK) {
        return result;
    }
    char path[32];
    sync_path(path, id);
    return sync_marker_matches(path, stamp, synced);
}

esp_err_t audio_store_sync_state(uint32_t id, bool *synced)
{
    if (id == 0 || !synced) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(clip_files_lock, portMAX_DELAY);
    const esp_err_t result = clip_sync_state(id, synced);
    xSemaphoreGive(clip_files_lock);
    return result;
}

static esp_err_t save_sync_marker(const char *path, const uint8_t stamp[SYNC_STAMP_BYTES])
{
    FILE *file = fopen(TEMP_SYNC_PATH, "wb");
    if (!file) {
        return ESP_FAIL;
    }
    const bool wrote = fwrite(stamp, 1, SYNC_STAMP_BYTES, file) == SYNC_STAMP_BYTES;
    // A mismatched marker is discarded only after its replacement has been written.
    if (fclose(file) == 0 && wrote && (unlink(path) == 0 || errno == ENOENT) &&
        rename(TEMP_SYNC_PATH, path) == 0) {
        return ESP_OK;
    }
    unlink(TEMP_SYNC_PATH);
    return ESP_FAIL;
}

// The caller holds lock. The blocked ID is set only for verified space failures.
static bool can_reclaim_space_with_clip(uint32_t id)
{
    return recovery_pending && id < space_blocked_capture_id;
}

static esp_err_t acknowledge_clip(uint32_t id, uint32_t bytes)
{
    uint8_t stamp[SYNC_STAMP_BYTES];
    esp_err_t result = clip_sync_stamp(id, stamp);
    if (result != ESP_OK) {
        return result;
    }
    if (bytes != read_le_u32(stamp + 1)) {
        return ESP_ERR_INVALID_SIZE;
    }

    char path[32];
    sync_path(path, id);
    // A repeated acknowledgement makes no writes.
    bool matches;
    result = sync_marker_matches(path, stamp, &matches);
    if (result == ESP_OK && !matches) {
        xSemaphoreTake(lock, portMAX_DELAY);
        // A durable receipt for an older clip can make it eligible to free space for the staged capture.
        const bool reclaim_receipt = status.ready && sequence_error == ESP_OK && can_reclaim_space_with_clip(id);
        // A late ACK for a previous clip must not trigger SPIFFS writes during the next recording.
        if (status.recording || status.stopping || status.usb_capture || update_reserved || mounting || publishing_recovery ||
            (recovery_pending && !reclaim_receipt)) {
            xSemaphoreGive(lock);
            return ESP_ERR_INVALID_STATE;
        }
        writing_receipt = true;
        xSemaphoreGive(lock);
        result = save_sync_marker(path, stamp);
        const uint32_t available = free_bytes();
        xSemaphoreTake(lock, portMAX_DELAY);
        status.free_bytes = available;
        writing_receipt = false;
        xSemaphoreGive(lock);
    }
    return result;
}

esp_err_t audio_store_acknowledge(uint32_t id, uint32_t bytes)
{
    if (id == 0 || bytes == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    // Hold the lock from the file check through publication so deletion cannot leave an orphan receipt.
    xSemaphoreTake(clip_files_lock, portMAX_DELAY);
    const esp_err_t result = acknowledge_clip(id, bytes);
    xSemaphoreGive(clip_files_lock);
    return result;
}

static esp_err_t newest_other_clip(uint32_t skip, uint32_t *latest)
{
    clip_catalog_t catalog;
    const esp_err_t result = scan_recording_catalog(skip, false, &catalog);
    if (result == ESP_OK) {
        *latest = catalog.latest_id;
    }
    return result;
}

static void remove_clip_sidecar(const char *path)
{
    if (unlink(path) != 0 && errno != ENOENT) {
        // Startup also removes sidecars whose audio file has been deleted.
        ESP_LOGW(TAG, "Could not remove recording sidecar %s: %d", path, errno);
    }
}

// Caller holds both the clip files lock and the recorder status lock.
static esp_err_t remove_acknowledged_clip(uint32_t id)
{
    uint32_t latest = status.latest_id;
    if (id == latest) {
        esp_err_t result = newest_other_clip(id, &latest);
        if (result != ESP_OK) {
            return result;
        }
        if (id > deleted_id) {
            // Flush the high-water mark before removing the on-disk evidence of the ID.
            result = store_deleted_id(id);
            if (result != ESP_OK) {
                return result;
            }
            deleted_id = id;
        }
    }
    char path[32];
    clip_path(path, id);
    esp_err_t result = ESP_OK;
    if (unlink(path) != 0) {
        result = errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        // SPIFFS can hide the name before recovering all pages. Keep the catalog accurate even on that failure.
        struct stat info;
        if (stat(path, &info) == 0 || errno != ENOENT) {
            return result;
        }
    }
    metadata_path(path, id);
    remove_clip_sidecar(path);
    color_path(path, id);
    remove_clip_sidecar(path);
    fingerprint_path(path, id);
    remove_clip_sidecar(path);
    sync_path(path, id);
    remove_clip_sidecar(path);
    --status.count;
    status.latest_id = latest;
    status.free_bytes = free_bytes();
    return result;
}

static void retry_capture_after_delete(void *arg)
{
    xSemaphoreTake(clip_files_lock, portMAX_DELAY);
    xSemaphoreTake(lock, portMAX_DELAY);
    const uint32_t blocked_id = space_blocked_capture_id;
    const uint32_t high_water = deleted_id;
    const esp_err_t sequence_result = sequence_error;
    xSemaphoreGive(lock);

    uint32_t next_blocked_id;
    const esp_err_t result = recover_capture(high_water, sequence_result, blocked_id, &next_blocked_id);
    clip_catalog_t catalog;
    const esp_err_t scan_result = scan_recording_catalog(0, false, &catalog);
    const uint32_t available = free_bytes();

    xSemaphoreTake(lock, portMAX_DELAY);
    status.ready = scan_result == ESP_OK;
    status.count = status.ready ? catalog.count : 0;
    status.latest_id = status.ready ? catalog.latest_id : 0;
    status.free_bytes = available;
    status.last_error = scan_result == ESP_OK ? result : scan_result;
    recovery_pending = status.last_error != ESP_OK;
    space_blocked_capture_id = scan_result == ESP_OK ? next_blocked_id : 0;
    publishing_recovery = false;
    xSemaphoreGive(lock);
    xSemaphoreGive(clip_files_lock);
    vTaskDelete(NULL);
}

static esp_err_t check_or_delete_clip(uint32_t id, bool remove_clip)
{
    if (id == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(clip_files_lock, portMAX_DELAY);
    bool synced;
    bool retry_capture = false;
    esp_err_t result = clip_sync_state(id, &synced);
    if (result == ESP_OK) {
        xSemaphoreTake(lock, portMAX_DELAY);
        const bool can_reclaim = can_reclaim_space_with_clip(id);
        if (!synced) {
            result = remove_clip ? ESP_ERR_INVALID_STATE : ESP_ERR_NOT_ALLOWED;
        } else if (status.recording || status.stopping || status.usb_capture || update_reserved ||
            mounting || publishing_recovery ||
            (recovery_pending && !can_reclaim)) {
            result = ESP_ERR_INVALID_STATE;
        } else if (sequence_error != ESP_OK) {
            result = sequence_error;
        } else if (remove_clip) {
            result = remove_acknowledged_clip(id);
            retry_capture = result == ESP_OK && can_reclaim;
            publishing_recovery = retry_capture;
        }
        xSemaphoreGive(lock);
    }
    xSemaphoreGive(clip_files_lock);
    if (retry_capture && xTaskCreate(retry_capture_after_delete, "audio_reclaim", 6144, NULL, 3, NULL) != pdPASS) {
        xSemaphoreTake(lock, portMAX_DELAY);
        status.last_error = ESP_ERR_NO_MEM;
        publishing_recovery = false;
        xSemaphoreGive(lock);
    }
    return result;
}

esp_err_t audio_store_check_delete(uint32_t id)
{
    return check_or_delete_clip(id, false);
}

esp_err_t audio_store_delete(uint32_t id)
{
    return check_or_delete_clip(id, true);
}
