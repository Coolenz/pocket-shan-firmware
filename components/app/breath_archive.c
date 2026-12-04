#include "breath_archive.h"

#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "wire_le.h"

enum {
    HISTORY_CAPACITY = 256, SHARD_CAPACITY = 8, SHARD_COUNT = HISTORY_CAPACITY / SHARD_CAPACITY + 1,
    STORE_VERSION = 1, STORE_HEADER = 6, STORE_ROW = 19, STORE_MAX_BYTES = STORE_HEADER + SHARD_CAPACITY * STORE_ROW,
    ANCHOR_CAPACITY = 8, ANCHOR_BYTES = 8,
    QUEUE_CAPACITY = 16,
    WIRE_VERSION = 1, REQUEST_BYTES = 9, REPLY_HEADER = 6, REPLY_ROW = 23,
    OBSERVATION_PRESENT = 1, OBSERVATION_FLAGS = 0x1f, TIME_IS_UTC = 0x80,
    EARLIEST_UTC_SECONDS = 1577836800,  // 2020-01-01
};

typedef struct {
    uint32_t cursor, sequence, time;
    uint8_t nonce[BREATH_ARCHIVE_NONCE_LEN];
    int16_t peak_pa;
    uint8_t flags;
} archive_record_t;

typedef struct {
    uint32_t epoch, uptime;
} archive_clock_t;

typedef struct {
    uint32_t cursor, offset;
} archive_anchor_t;

typedef struct {
    uint32_t sequence, time, barrier;
    int16_t peak_pa;
    uint8_t flags;
} archive_work_t;

static const char *TAG = "breath_archive";
static const char *ANCHOR_KEY = "clock_v1";
static portMUX_TYPE archive_lock = portMUX_INITIALIZER_UNLOCKED;
static StaticQueue_t queue_storage;
static uint8_t queue_bytes[QUEUE_CAPACITY * sizeof(archive_work_t)];
static QueueHandle_t work_queue;
static StaticSemaphore_t write_gate_storage;
static SemaphoreHandle_t write_gate;
static nvs_handle_t storage;
static archive_record_t records[HISTORY_CAPACITY];
static uint8_t current_nonce[BREATH_ARCHIVE_NONCE_LEN];
static archive_clock_t current_clock;
static archive_anchor_t anchors[ANCHOR_CAPACITY];
static uint32_t latest_relative_cursor;
static uint32_t latest_cursor, barrier_requested, barrier_finished;
static esp_err_t worker_error = ESP_ERR_INVALID_STATE;
static bool readable, anchor_writable, anchor_pending, anchor_retry_used;

static void shard_key(char key[4], uint32_t cursor)
{
    const unsigned index = ((cursor - 1) / SHARD_CAPACITY) % SHARD_COUNT;
    key[0] = 'g';
    key[1] = '0' + index / 10;
    key[2] = '0' + index % 10;
    key[3] = '\0';
}

static archive_record_t *record_slot(uint32_t cursor)
{
    return &records[(cursor - 1) % HISTORY_CAPACITY];
}

static uint32_t oldest_cursor(uint32_t latest)
{
    return latest >= HISTORY_CAPACITY ? latest - HISTORY_CAPACITY + 1 : 1;
}

static bool valid_flags(uint8_t flags)
{
    return (flags & OBSERVATION_PRESENT) && !(flags & ~OBSERVATION_FLAGS);
}

static void encode_record(uint8_t *bytes, const archive_record_t *record)
{
    memcpy(bytes, record->nonce, BREATH_ARCHIVE_NONCE_LEN);
    write_u32(bytes + 8, record->sequence);
    write_u32(bytes + 12, record->time);
    write_u16(bytes + 16, (uint16_t)record->peak_pa);
    bytes[18] = record->flags;
}

static uint32_t epoch_at(archive_clock_t clock, uint32_t uptime)
{
    const int64_t result = (int64_t)clock.epoch + uptime - clock.uptime;
    return clock.epoch && result >= EARLIEST_UTC_SECONDS && result <= UINT32_MAX ? (uint32_t)result : 0;
}

// The caller holds archive_lock. The anchor's last relative record identifies its boot without a second nonce.
static uint32_t archived_epoch(const archive_record_t *record)
{
    for (unsigned i = 0; i < ANCHOR_CAPACITY; ++i) {
        const archive_anchor_t anchor = anchors[i];
        if (anchor.cursor >= record->cursor) {
            const archive_record_t *end = record_slot(anchor.cursor);
            if (end->cursor == anchor.cursor && !(end->flags & TIME_IS_UTC) &&
                memcmp(end->nonce, record->nonce, sizeof(record->nonce)) == 0) {
                const uint64_t epoch = (uint64_t)anchor.offset + record->time;
                return epoch >= EARLIEST_UTC_SECONDS && epoch <= UINT32_MAX ? (uint32_t)epoch : 0;
            }
        }
    }
    return 0;
}

static esp_err_t load_shard(unsigned index)
{
    char key[4];
    shard_key(key, index * SHARD_CAPACITY + 1);
    uint8_t bytes[STORE_MAX_BYTES];
    size_t length = sizeof(bytes);
    const esp_err_t result = nvs_get_blob(storage, key, bytes, &length);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (result != ESP_OK) {
        return result;
    }
    if (length < STORE_HEADER || bytes[0] != STORE_VERSION || !bytes[1] || bytes[1] > SHARD_CAPACITY ||
        length != STORE_HEADER + (size_t)bytes[1] * STORE_ROW) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const uint32_t first = read_u32(bytes + 2);
    const unsigned count = bytes[1];
    if (!first || (first - 1) % SHARD_CAPACITY || ((first - 1) / SHARD_CAPACITY) % SHARD_COUNT != index ||
        UINT32_MAX - first < count - 1) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    archive_record_t shard[SHARD_CAPACITY];
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *row = bytes + STORE_HEADER + i * STORE_ROW;
        archive_record_t *record = &shard[i];
        *record = (archive_record_t){
            .cursor = first + i, .sequence = read_u32(row + 8), .time = read_u32(row + 12),
            .peak_pa = (int16_t)read_u16(row + 16), .flags = row[18],
        };
        memcpy(record->nonce, row, sizeof(record->nonce));
        if (!record->sequence || !valid_flags(record->flags & ~TIME_IS_UTC) ||
            ((record->flags & TIME_IS_UTC) && record->time < EARLIEST_UTC_SECONDS)) {
            return ESP_ERR_INVALID_RESPONSE;
        }
    }
    // The extra shard can overlap one end of the 256-slot RAM ring; retain the higher cursor.
    for (unsigned i = 0; i < count; ++i) {
        const archive_record_t *record = &shard[i];
        archive_record_t *slot = record_slot(record->cursor);
        if (record->cursor > slot->cursor) {
            *slot = *record;
        }
        if (record->cursor > latest_cursor) {
            latest_cursor = record->cursor;
        }
    }
    return ESP_OK;
}

static esp_err_t store_blob(const char *key, const uint8_t *bytes, size_t length)
{
    esp_err_t result = ESP_FAIL;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        result = nvs_set_blob(storage, key, bytes, length);
        if (result == ESP_OK) {
            result = nvs_commit(storage);
        }
        if (result == ESP_OK || result == ESP_ERR_NVS_REMOVE_FAILED) {
            // REMOVE_FAILED can leave an old and a new value. Let NVS reconcile them on restart.
            break;
        }
    }
    return result;
}

static esp_err_t load_anchors(void)
{
    uint8_t bytes[ANCHOR_CAPACITY * ANCHOR_BYTES];
    size_t length = sizeof(bytes);
    esp_err_t result = nvs_get_blob(storage, ANCHOR_KEY, bytes, &length);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (result != ESP_OK) {
        return result;
    }
    if (length != sizeof(bytes)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    archive_anchor_t loaded[ANCHOR_CAPACITY];
    for (unsigned i = 0; i < ANCHOR_CAPACITY; ++i) {
        const uint8_t *entry = bytes + i * ANCHOR_BYTES;
        loaded[i] = (archive_anchor_t){ .cursor = read_u32(entry), .offset = read_u32(entry + 4) };
        if (!loaded[i].cursor && loaded[i].offset) {
            return ESP_ERR_INVALID_RESPONSE;
        }
    }
    memcpy(anchors, loaded, sizeof(anchors));
    return ESP_OK;
}

static void persist_pending_anchor(void)
{
    archive_anchor_t updated[ANCHOR_CAPACITY];
    unsigned slot = ANCHOR_CAPACITY;
    portENTER_CRITICAL(&archive_lock);
    if (!anchor_pending) {
        portEXIT_CRITICAL(&archive_lock);
        return;
    }
    anchor_pending = false;
    const uint32_t oldest = oldest_cursor(latest_cursor);
    if (latest_relative_cursor >= oldest) {
        for (unsigned i = 0; i < ANCHOR_CAPACITY; ++i) {
            if (anchors[i].cursor < oldest) {
                slot = i;
                break;
            }
        }
    }
    if (slot < ANCHOR_CAPACITY) {
        memcpy(updated, anchors, sizeof(updated));
        updated[slot] = (archive_anchor_t){ .cursor = latest_relative_cursor,
                                          .offset = current_clock.epoch - current_clock.uptime };
    }
    portEXIT_CRITICAL(&archive_lock);
    if (slot == ANCHOR_CAPACITY) {
        return;
    }
    uint8_t bytes[ANCHOR_CAPACITY * ANCHOR_BYTES];
    for (unsigned i = 0; i < ANCHOR_CAPACITY; ++i) {
        uint8_t *entry = bytes + i * ANCHOR_BYTES;
        write_u32(entry, updated[i].cursor);
        write_u32(entry + 4, updated[i].offset);
    }
    const esp_err_t result = store_blob(ANCHOR_KEY, bytes, sizeof(bytes));
    if (result != ESP_OK) {
        portENTER_CRITICAL(&archive_lock);
        if (result != ESP_ERR_NVS_REMOVE_FAILED && !anchor_retry_used) {
            // Retry at most once, on later work. A bad NVS partition must not keep this worker awake.
            anchor_pending = true;
            anchor_retry_used = true;
        }
        portEXIT_CRITICAL(&archive_lock);
        ESP_LOGW(TAG, "Could not preserve the breath archive clock: %s", esp_err_to_name(result));
        return;
    }
    portENTER_CRITICAL(&archive_lock);
    memcpy(anchors, updated, sizeof(anchors));
    portEXIT_CRITICAL(&archive_lock);
}

static esp_err_t append_record(const archive_work_t *work)
{
    archive_record_t record = { .sequence = work->sequence, .time = work->time,
                                .peak_pa = work->peak_pa, .flags = work->flags };
    memcpy(record.nonce, current_nonce, sizeof(record.nonce));
    uint8_t bytes[STORE_MAX_BYTES];
    portENTER_CRITICAL(&archive_lock);
    if (latest_cursor == UINT32_MAX) {
        portEXIT_CRITICAL(&archive_lock);
        return ESP_ERR_INVALID_STATE;
    }
    record.cursor = latest_cursor + 1;
    const unsigned prior = latest_cursor % SHARD_CAPACITY;
    const uint32_t first = record.cursor - prior;
    const uint32_t epoch = epoch_at(current_clock, record.time);
    if (epoch) {
        record.time = epoch;
        record.flags |= TIME_IS_UTC;
    }
    for (unsigned i = 0; i < prior; ++i) {
        const archive_record_t *previous = record_slot(first + i);
        if (previous->cursor != first + i) {
            portEXIT_CRITICAL(&archive_lock);
            return ESP_ERR_INVALID_STATE;
        }
        encode_record(bytes + STORE_HEADER + i * STORE_ROW, previous);
    }
    portEXIT_CRITICAL(&archive_lock);
    bytes[0] = STORE_VERSION;
    bytes[1] = prior + 1;
    write_u32(bytes + 2, first);
    encode_record(bytes + STORE_HEADER + prior * STORE_ROW, &record);
    char key[4];
    shard_key(key, first);
    const esp_err_t result = store_blob(key, bytes, STORE_HEADER + (prior + 1) * STORE_ROW);
    if (result == ESP_OK) {
        portENTER_CRITICAL(&archive_lock);
        *record_slot(record.cursor) = record;
        latest_cursor = record.cursor;
        if (!(record.flags & TIME_IS_UTC)) {
            latest_relative_cursor = record.cursor;
        }
        portEXIT_CRITICAL(&archive_lock);
    }
    return result;
}

static void archive_worker(void *arg)
{
    (void)arg;
    archive_work_t work;
    for (;;) {
        // A paused worker leaves work in FIFO order and does not hold the gate while idle.
        if (xQueuePeek(work_queue, &work, portMAX_DELAY) != pdTRUE ||
            xSemaphoreTake(write_gate, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (xQueueReceive(work_queue, &work, 0) != pdTRUE) {
            xSemaphoreGive(write_gate);
            continue;
        }
        const esp_err_t result = work.sequence ? append_record(&work) : ESP_OK;
        if (result != ESP_OK) {
            portENTER_CRITICAL(&archive_lock);
            worker_error = result;
            portEXIT_CRITICAL(&archive_lock);
            ESP_LOGW(TAG, "Breath archive writes paused: %s", esp_err_to_name(result));
            nvs_close(storage);
            xSemaphoreGive(write_gate);
            vTaskDelete(NULL);
            return;
        }
        persist_pending_anchor();
        if (work.barrier) {
            portENTER_CRITICAL(&archive_lock);
            barrier_finished = work.barrier;
            portEXIT_CRITICAL(&archive_lock);
        }
        xSemaphoreGive(write_gate);
    }
}

static esp_err_t initialize_archive(const uint8_t nonce[BREATH_ARCHIVE_NONCE_LEN])
{
    esp_err_t result = nvs_open("breath_archive", NVS_READWRITE, &storage);
    if (result != ESP_OK) {
        return result;
    }
    memcpy(current_nonce, nonce, sizeof(current_nonce));
    for (unsigned i = 0; i < SHARD_COUNT; ++i) {
        const esp_err_t shard_result = load_shard(i);
        if (shard_result != ESP_OK && result == ESP_OK) {
            result = shard_result;
        }
    }
    const esp_err_t anchor_result = load_anchors();
    anchor_writable = anchor_result == ESP_OK;
    if (!anchor_writable) {
        ESP_LOGW(TAG, "Breath archive clock unavailable: %s", esp_err_to_name(anchor_result));
    }
    readable = true;
    if (result != ESP_OK) {
        // A corrupt or newer shard might contain a higher cursor. Keep the readable data without overwriting it.
        nvs_close(storage);
        worker_error = result;
        return result;
    }
    work_queue = xQueueCreateStatic(QUEUE_CAPACITY, sizeof(archive_work_t), queue_bytes, &queue_storage);
    if (!work_queue || xTaskCreate(archive_worker, "breath_archive", 4096, NULL, 3, NULL) != pdPASS) {
        nvs_close(storage);
        worker_error = ESP_ERR_NO_MEM;
        return worker_error;
    }
    worker_error = ESP_OK;
    return ESP_OK;
}

esp_err_t breath_archive_init(const uint8_t nonce[BREATH_ARCHIVE_NONCE_LEN])
{
    if (!nonce) {
        return ESP_ERR_INVALID_ARG;
    }
    SemaphoreHandle_t gate = xSemaphoreCreateMutexStatic(&write_gate_storage);
    if (!gate) {
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(gate, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    // Opening a missing read-write NVS namespace can itself change flash.
    write_gate = gate;
    const esp_err_t result = initialize_archive(nonce);
    xSemaphoreGive(gate);
    return result;
}

bool breath_archive_reserve_usb_capture(void)
{
    return !write_gate || xSemaphoreTake(write_gate, 0) == pdTRUE;
}

void breath_archive_release_usb_capture(void)
{
    if (write_gate) {
        xSemaphoreGive(write_gate);
    }
}

esp_err_t breath_archive_submit(uint32_t sequence, uint64_t completed_at_ms, uint8_t flags, int16_t peak_pa)
{
    const uint64_t time = completed_at_ms / 1000;
    if (!sequence || !valid_flags(flags) || time > UINT32_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&archive_lock);
    const esp_err_t result = worker_error;
    portEXIT_CRITICAL(&archive_lock);
    if (result != ESP_OK) {
        return result;
    }
    const archive_work_t work = { .sequence = sequence, .time = time, .peak_pa = peak_pa, .flags = flags };
    return xQueueSend(work_queue, &work, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t breath_archive_read(uint64_t now_ms, const uint8_t *request, size_t length,
                              uint8_t *data, size_t capacity, size_t *written)
{
    if (!request || length != REQUEST_BYTES || request[0] != WIRE_VERSION || !data || !written) {
        return ESP_ERR_INVALID_ARG;
    }
    if (capacity < REPLY_HEADER) {
        return ESP_ERR_INVALID_SIZE;
    }
    const uint32_t after = read_u32(request + 1);
    const uint32_t unix_seconds = read_u32(request + 5);
    archive_record_t page[SHARD_CAPACITY];
    uint32_t epochs[SHARD_CAPACITY];
    unsigned count = 0;
    bool wake_archive = false;
    portENTER_CRITICAL(&archive_lock);
    if (!readable) {
        portEXIT_CRITICAL(&archive_lock);
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t latest = latest_cursor;
    const uint32_t oldest = oldest_cursor(latest);
    if (after < latest) {
        uint32_t cursor = after < oldest ? oldest : after + 1;
        for (;;) {
            const archive_record_t *record = record_slot(cursor);
            if (record->cursor == cursor) {
                page[count++] = *record;
            }
            if (cursor == latest || count == SHARD_CAPACITY) {
                break;
            }
            ++cursor;
        }
    }
    const size_t reply_size = REPLY_HEADER + count * REPLY_ROW;
    if (capacity < reply_size) {
        portEXIT_CRITICAL(&archive_lock);
        return ESP_ERR_INVALID_SIZE;
    }
    if (!current_clock.epoch && unix_seconds >= EARLIEST_UTC_SECONDS && now_ms / 1000 <= unix_seconds) {
        current_clock = (archive_clock_t){ .epoch = unix_seconds, .uptime = now_ms / 1000 };
        wake_archive = anchor_writable && worker_error == ESP_OK;
        anchor_pending = wake_archive;
    }
    for (unsigned i = 0; i < count; ++i) {
        const archive_record_t *record = &page[i];
        if (record->flags & TIME_IS_UTC) {
            epochs[i] = record->time;
        } else if (memcmp(record->nonce, current_nonce, sizeof(record->nonce)) == 0) {
            epochs[i] = epoch_at(current_clock, record->time);
        } else {
            epochs[i] = archived_epoch(record);
        }
    }
    portEXIT_CRITICAL(&archive_lock);
    if (wake_archive) {
        const archive_work_t wake = { 0 };
        // If it is full, the worker will see anchor_pending while processing an existing item.
        xQueueSend(work_queue, &wake, 0);
    }

    data[0] = WIRE_VERSION;
    data[1] = count;
    write_u32(data + 2, latest);
    for (unsigned i = 0; i < count; ++i) {
        const archive_record_t *record = &page[i];
        uint8_t *row = data + REPLY_HEADER + i * REPLY_ROW;
        write_u32(row, record->cursor);
        memcpy(row + 4, record->nonce, sizeof(record->nonce));
        write_u32(row + 12, record->sequence);
        row[16] = record->flags & OBSERVATION_FLAGS;
        write_u16(row + 17, (uint16_t)record->peak_pa);
        write_u32(row + 19, epochs[i]);
    }
    *written = reply_size;
    return ESP_OK;
}

esp_err_t breath_archive_flush(uint32_t timeout_ms)
{
    portENTER_CRITICAL(&archive_lock);
    esp_err_t result = worker_error;
    if (++barrier_requested == 0) {
        ++barrier_requested;
    }
    const uint32_t barrier = barrier_requested;
    portEXIT_CRITICAL(&archive_lock);
    if (result != ESP_OK) {
        return result;
    }
    const archive_work_t work = { .barrier = barrier };
    TickType_t remaining = pdMS_TO_TICKS(timeout_ms);
    TimeOut_t timeout;
    vTaskSetTimeOutState(&timeout);
    if (xQueueSend(work_queue, &work, remaining) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    for (;;) {
        portENTER_CRITICAL(&archive_lock);
        const bool done = (int32_t)(barrier_finished - barrier) >= 0;
        result = worker_error;
        portEXIT_CRITICAL(&archive_lock);
        if (done || result != ESP_OK) {
            return result;
        }
        if (xTaskCheckForTimeOut(&timeout, &remaining) == pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
}
