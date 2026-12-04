#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "breath_history.h"
#include "freertos/FreeRTOS.h"

enum { PAGE_BYTES = 102, HEADER_BYTES = 14, RECORD_BYTES = 11 };

void portENTER_CRITICAL(portMUX_TYPE *lock)
{
    assert(!lock->locked);
    lock->locked = true;
}

void portEXIT_CRITICAL(portMUX_TYPE *lock)
{
    assert(lock->locked);
    lock->locked = false;
}

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t)data[0] | (uint32_t)data[1] << 8 | (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}

static size_t read_page(uint64_t now, uint32_t after, uint8_t response[PAGE_BYTES])
{
    const uint8_t request[5] = {1, after, after >> 8, after >> 16, after >> 24};
    size_t written = 0;
    assert(breath_history_read(now, request, sizeof(request), response, PAGE_BYTES, &written) == ESP_OK);
    assert(response[0] == 1);
    assert(written == HEADER_BYTES + (size_t)response[1] * RECORD_BYTES);
    return written;
}

static void test_replay_window(void)
{
    const uint8_t nonce[BREATH_BOOT_NONCE_LEN] = {0x78, 0xe1, 0xbe, 0x03, 0xa2, 0x42, 0x7a, 0x1b};
    const uint8_t invalid_breath_flags[] = {0x05, 0x0d, 0x15};
    uint8_t response[PAGE_BYTES];
    const uint64_t base_time = UINT64_C(1) << 33;
    breath_history_init(nonce);
    assert(read_page(base_time, 0, response) == HEADER_BYTES);
    assert(response[1] == 0 && read_le32(response + 10) == 0);
    assert(memcmp(response + 2, nonce, sizeof(nonce)) == 0);

    for (uint32_t sequence = 1; sequence <= 80; ++sequence) {
        const int16_t peak = sequence % 2 ? INT16_MIN : -321;
        breath_history_append(sequence, base_time + sequence * 12000, sequence % 2 == 0, peak, sequence % 3);
    }

    const uint64_t now = base_time + 81 * 12000;
    uint32_t after = 0;
    for (uint32_t first = 17; first <= 80; first += 8) {
        assert(read_page(now, after, response) == PAGE_BYTES);
        assert(response[1] == 8 && read_le32(response + 10) == 80);
        assert(memcmp(response + 2, nonce, sizeof(nonce)) == 0);
        for (size_t i = 0; i < response[1]; ++i) {
            const uint32_t sequence = first + (uint32_t)i;
            const uint8_t *entry = response + HEADER_BYTES + i * RECORD_BYTES;
            assert(read_le32(entry) == sequence);
            assert(entry[4] == (invalid_breath_flags[sequence % 3] | (sequence % 2 ? 0 : 2)));
            assert(entry[5] == (sequence % 2 ? 0 : 0xbf));
            assert(entry[6] == (sequence % 2 ? 0x80 : 0xfe));
            assert(read_le32(entry + 7) == (81 - sequence) * 12000);
            after = sequence;
        }
    }
    assert(after == 80);
    assert(read_page(now, after, response) == HEADER_BYTES);
    assert(response[1] == 0 && read_le32(response + 10) == 80);
    assert(read_page(now, 78, response) == HEADER_BYTES + 2 * RECORD_BYTES);
    assert(read_le32(response + HEADER_BYTES) == 79);
}

static void test_bounds_and_reset(void)
{
    const uint8_t nonce[BREATH_BOOT_NONCE_LEN] = {6, 7, 8, 9, 10, 11, 12, 13};
    const uint8_t previous_nonce[BREATH_BOOT_NONCE_LEN] = {0};
    uint8_t response[PAGE_BYTES];
    const uint64_t completed = UINT64_C(1) << 40;
    breath_history_init(previous_nonce);
    breath_history_append(65537, completed, true, 130, UINT8_MAX);
    const uint8_t request[5] = {1, 0, 0, 1, 0};
    const uint8_t bad_version[5] = {2, 0, 0, 0, 0};
    size_t written = 99;
    assert(breath_history_read(completed, request, 4, response, sizeof(response), &written) == ESP_ERR_INVALID_ARG);
    assert(breath_history_read(completed, bad_version, 5, response, sizeof(response), &written) == ESP_ERR_INVALID_ARG);
    assert(breath_history_read(completed, request, 5, response, HEADER_BYTES, &written) == ESP_ERR_INVALID_SIZE);
    assert(written == 99);

    assert(read_page(completed - 5, 65536, response) == HEADER_BYTES + RECORD_BYTES);
    assert(read_le32(response + HEADER_BYTES) == 65537);
    assert(response[HEADER_BYTES + 4] == 3);
    assert(read_le32(response + HEADER_BYTES + 7) == 0);
    assert(read_page(completed + (uint64_t)UINT32_MAX + 2, 65536, response) == HEADER_BYTES + RECORD_BYTES);
    assert(read_le32(response + HEADER_BYTES + 7) == UINT32_MAX);

    breath_history_init(nonce);
    assert(read_page(completed, 0, response) == HEADER_BYTES);
    assert(response[1] == 0 && read_le32(response + 10) == 0);
    assert(memcmp(response + 2, nonce, sizeof(nonce)) == 0);
}

int main(void)
{
    test_replay_window();
    test_bounds_and_reset();
    puts("Breath replay presets, pagination, eviction, timing bounds and reset passed");
    return 0;
}
