#include "breath_history.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "wire_le.h"

enum {
    HISTORY_CAPACITY = 64, PAGE_CAPACITY = 8, REPLAY_VERSION = 1,
    REQUEST_BYTES = 5, HEADER_BYTES = 14, ENTRY_BYTES = 11,
    BREATH_PRESENT = 1 << 0, BREATH_VALID = 1 << 1, BREATH_PRESET_PRESENT = 1 << 2,
    BREATH_PRESET_SHIFT = 3,
};

typedef struct {
    uint64_t completed_at_ms;
    uint32_t sequence;
    int16_t peak_pa;
    uint8_t flags;
} breath_record_t;

static portMUX_TYPE history_lock = portMUX_INITIALIZER_UNLOCKED;
static breath_record_t records[HISTORY_CAPACITY];
static uint8_t boot_nonce[BREATH_BOOT_NONCE_LEN];
static size_t next_record;
static size_t record_count;

uint8_t breath_observation_flags(bool valid, uint8_t preset)
{
    uint8_t flags = BREATH_PRESENT | (valid ? BREATH_VALID : 0);
    if (preset < BREATH_WIRE_PRESET_COUNT) {
        flags |= BREATH_PRESET_PRESENT | (preset << BREATH_PRESET_SHIFT);
    }
    return flags;
}

void breath_history_init(const uint8_t nonce[BREATH_BOOT_NONCE_LEN])
{
    portENTER_CRITICAL(&history_lock);
    memcpy(boot_nonce, nonce, sizeof(boot_nonce));
    next_record = 0;
    record_count = 0;
    portEXIT_CRITICAL(&history_lock);
}

void breath_history_append(uint32_t sequence, uint64_t completed_at_ms, bool valid, int16_t peak_pa, uint8_t preset)
{
    const uint8_t flags = breath_observation_flags(valid, preset);
    portENTER_CRITICAL(&history_lock);
    records[next_record] = (breath_record_t){
        .completed_at_ms = completed_at_ms, .sequence = sequence, .peak_pa = peak_pa, .flags = flags,
    };
    next_record = (next_record + 1) % HISTORY_CAPACITY;
    if (record_count < HISTORY_CAPACITY) {
        ++record_count;
    }
    portEXIT_CRITICAL(&history_lock);
}

esp_err_t breath_history_read(uint64_t now_ms, const uint8_t *request, size_t length,
                              uint8_t *data, size_t capacity, size_t *written)
{
    if (!request || !data || !written || length != REQUEST_BYTES || request[0] != REPLAY_VERSION) {
        return ESP_ERR_INVALID_ARG;
    }
    if (capacity < HEADER_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }

    const uint32_t after_sequence = read_u32(request + 1);
    breath_record_t page[PAGE_CAPACITY];
    uint8_t nonce[BREATH_BOOT_NONCE_LEN];
    size_t count = 0;
    uint32_t latest_sequence = 0;
    portENTER_CRITICAL(&history_lock);
    memcpy(nonce, boot_nonce, sizeof(nonce));
    if (record_count) {
        latest_sequence = records[(next_record + HISTORY_CAPACITY - 1) % HISTORY_CAPACITY].sequence;
        const size_t first = (next_record + HISTORY_CAPACITY - record_count) % HISTORY_CAPACITY;
        for (size_t i = 0; i < record_count && count < PAGE_CAPACITY; ++i) {
            const breath_record_t *record = &records[(first + i) % HISTORY_CAPACITY];
            if (record->sequence > after_sequence) {
                page[count++] = *record;
            }
        }
    }
    portEXIT_CRITICAL(&history_lock);

    const size_t response_size = HEADER_BYTES + count * ENTRY_BYTES;
    if (capacity < response_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    data[0] = REPLAY_VERSION;
    data[1] = (uint8_t)count;
    memcpy(data + 2, nonce, sizeof(nonce));
    write_u32(data + 10, latest_sequence);
    for (size_t i = 0; i < count; ++i) {
        const breath_record_t *record = &page[i];
        uint8_t *entry = data + HEADER_BYTES + i * ENTRY_BYTES;
        const uint64_t age = now_ms < record->completed_at_ms ? 0 : now_ms - record->completed_at_ms;
        write_u32(entry, record->sequence);
        entry[4] = record->flags;
        write_u16(entry + 5, (uint16_t)record->peak_pa);
        write_u32(entry + 7, age > UINT32_MAX ? UINT32_MAX : (uint32_t)age);
    }
    *written = response_size;
    return ESP_OK;
}
