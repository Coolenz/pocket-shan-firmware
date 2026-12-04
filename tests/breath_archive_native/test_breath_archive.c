#include <assert.h>
#include <errno.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "breath_archive.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "wire_le.h"

enum { UTC = 1700000000, ROW = 23, HEADER = 6, CAPACITY = 190 };
static const uint8_t first_boot[] = {1, 2, 3, 4, 5, 6, 7, 8};
static const uint8_t second_boot[] = {8, 7, 6, 5, 4, 3, 2, 1};
static TaskFunction_t worker;
static jmp_buf pause_worker;
static TickType_t ticks;
static bool lock_taken, worker_running, pause_writes, fail_remove;
static bool committing_anchor, fail_anchor_writes;
static bool usb_capture_reserved, probe_capture_during_nvs;
static unsigned capture_rejections;
static unsigned set_calls, commit_calls, set_failures, commit_failures;
static unsigned anchor_set_calls, anchor_commit_calls, anchor_failures;

void portENTER_CRITICAL(portMUX_TYPE *lock)
{
    assert(!lock->locked && !lock_taken);
    lock_taken = lock->locked = true;
}

void portEXIT_CRITICAL(portMUX_TYPE *lock)
{
    assert(lock->locked && lock_taken);
    lock_taken = lock->locked = false;
}

QueueHandle_t xQueueCreateStatic(unsigned capacity, size_t item_size, uint8_t *bytes, StaticQueue_t *queue)
{
    *queue = (StaticQueue_t){ .capacity = capacity, .item_size = item_size, .bytes = bytes };
    return queue;
}

BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait)
{
    assert(!lock_taken);
    while (queue->count == queue->capacity && wait) {
        vTaskDelay(1);
        --wait;
    }
    if (queue->count == queue->capacity) {
        return pdFALSE;
    }
    const size_t slot = (queue->first + queue->count) % queue->capacity;
    memcpy(queue->bytes + slot * queue->item_size, item, queue->item_size);
    ++queue->count;
    return pdTRUE;
}

BaseType_t xQueuePeek(QueueHandle_t queue, void *item, TickType_t wait)
{
    assert(!lock_taken && worker_running && (wait == 0 || wait == portMAX_DELAY));
    if (!queue->count) {
        if (wait == portMAX_DELAY) {
            longjmp(pause_worker, 1);
        }
        return pdFALSE;
    }
    memcpy(item, queue->bytes + queue->first * queue->item_size, queue->item_size);
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait)
{
    if (xQueuePeek(queue, item, wait) != pdTRUE) {
        return pdFALSE;
    }
    queue->first = (queue->first + 1) % queue->capacity;
    --queue->count;
    return pdTRUE;
}

SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *storage)
{
    *storage = (StaticSemaphore_t){0};
    return storage;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t wait)
{
    assert(!lock_taken && (wait == 0 || wait == portMAX_DELAY));
    if (semaphore->taken) {
        if (wait == portMAX_DELAY) {
            assert(worker_running);
            longjmp(pause_worker, 1);
        }
        return pdFALSE;
    }
    semaphore->taken = true;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore)
{
    assert(!lock_taken && semaphore->taken);
    semaphore->taken = false;
    return pdTRUE;
}

BaseType_t xTaskCreate(TaskFunction_t task, const char *name, unsigned stack, void *argument, unsigned priority, void *handle)
{
    assert(!worker && strcmp(name, "breath_archive") == 0 && stack && priority && !argument && !handle);
    worker = task;
    return pdPASS;
}

static void drain(void)
{
    if (!worker || pause_writes) {
        return;
    }
    worker_running = true;
    if (setjmp(pause_worker) == 0) {
        worker(NULL);
        assert(!worker);
    }
    worker_running = false;
}

void vTaskDelete(void *task)
{
    assert(worker_running && !task);
    worker = NULL;
}

void vTaskSetTimeOutState(TimeOut_t *state)
{
    *state = ticks;
}

BaseType_t xTaskCheckForTimeOut(TimeOut_t *state, TickType_t *remaining)
{
    const TickType_t elapsed = ticks - *state;
    if (elapsed >= *remaining) {
        return pdTRUE;
    }
    *state = ticks;
    *remaining -= elapsed;
    return pdFALSE;
}

void vTaskDelay(TickType_t duration)
{
    ticks += duration;
    drain();
}

static void check_nvs_write_exclusion(void)
{
    assert(!usb_capture_reserved);
    if (probe_capture_during_nvs) {
        const TickType_t start = ticks;
        assert(!breath_archive_reserve_usb_capture() && ticks == start);
        ++capture_rejections;
    }
}

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle)
{
    assert(!lock_taken && strcmp(name, "breath_archive") == 0 && mode == NVS_READWRITE);
    check_nvs_write_exclusion();
    *handle = 14;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *value, size_t *length)
{
    assert(handle == 14 && !lock_taken && !usb_capture_reserved);
    FILE *file = fopen(key, "rb");
    if (!file) {
        return errno == ENOENT ? ESP_ERR_NVS_NOT_FOUND : ESP_FAIL;
    }
    const size_t bytes = fread(value, 1, *length, file);
    const bool fits = fgetc(file) == EOF;
    assert(!ferror(file) && fclose(file) == 0);
    *length = bytes;
    return fits ? ESP_OK : ESP_ERR_NVS_INVALID_LENGTH;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length)
{
    assert(handle == 14 && !lock_taken && worker_running);
    check_nvs_write_exclusion();
    committing_anchor = strcmp(key, "clock_v1") == 0;
    if (committing_anchor) {
        ++anchor_set_calls;
        assert(length == 64);
        if (fail_anchor_writes) {
            return ESP_FAIL;
        }
    } else {
        ++set_calls;
    }
    unsigned *failures = committing_anchor ? &anchor_failures : &set_failures;
    if (*failures) {
        --*failures;
        return ESP_FAIL;
    }
    const char *cut = getenv("TOY_ARCHIVE_CUT");
    if (cut && strcmp(cut, committing_anchor ? "before-anchor" : "before-value") == 0) {
        _Exit(86);
    }
    FILE *file = fopen(key, "wb");
    assert(file && fwrite(value, 1, length, file) == length && fclose(file) == 0);
    if (cut && strcmp(cut, committing_anchor ? "after-anchor" : "after-value") == 0) {
        _Exit(87);
    }
    return fail_remove ? ESP_ERR_NVS_REMOVE_FAILED : ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    assert(handle == 14 && !lock_taken && worker_running);
    check_nvs_write_exclusion();
    if (committing_anchor) {
        ++anchor_commit_calls;
        return ESP_OK;
    }
    ++commit_calls;
    if (commit_failures) {
        --commit_failures;
        return ESP_FAIL;
    }
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle)
{
    assert(handle == 14 && !lock_taken);
    assert(!usb_capture_reserved);
}

typedef struct {
    uint8_t data[CAPACITY];
} response_t;

static response_t read_page(uint32_t after, uint64_t now, uint32_t epoch, uint32_t latest, unsigned count)
{
    uint8_t request[9] = { 1 };
    write_u32(request + 1, after);
    write_u32(request + 5, epoch);
    response_t page;
    size_t written = 0;
    assert(breath_archive_read(now, request, sizeof(request), page.data, sizeof(page.data), &written) == ESP_OK);
    assert(page.data[0] == 1 && page.data[1] == count && read_u32(page.data + 2) == latest);
    assert(written == HEADER + count * ROW);
    return page;
}

static void check_row(response_t page, unsigned slot, uint32_t cursor, const uint8_t *nonce, uint32_t sequence,
                      uint8_t flags, int16_t peak, uint32_t epoch)
{
    const uint8_t *row = page.data + HEADER + slot * ROW;
    assert(read_u32(row) == cursor && memcmp(row + 4, nonce, 8) == 0 && read_u32(row + 12) == sequence);
    assert(row[16] == flags && (int16_t)read_u16(row + 17) == peak && read_u32(row + 19) == epoch);
}

static void test_timing(void)
{
    assert(breath_archive_init(first_boot) == ESP_OK);
    assert(breath_archive_submit(0, 5000, 1, 15) == ESP_ERR_INVALID_ARG);
    assert(breath_archive_submit(11, 5000, 0x81, 15) == ESP_ERR_INVALID_ARG);
    assert(breath_archive_submit(11, 5000, 0x17, -123) == ESP_OK);
    assert(!set_calls);
    read_page(0, 10000, 0, 0, 0);
    assert(breath_archive_flush(50) == ESP_OK && set_calls == 1 && commit_calls == 1);
    check_row(read_page(0, 10000, 123, 1, 1), 0, 1, first_boot, 11, 0x17, -123, 0);

    uint8_t request[9] = { 1 }, reply[HEADER];
    size_t unused = 0;
    write_u32(request + 5, UTC + 999);
    assert(breath_archive_read(10000, request, sizeof(request), reply, sizeof(reply), &unused) == ESP_ERR_INVALID_SIZE);
    check_row(read_page(0, 10000, UTC, 1, 1), 0, 1, first_boot, 11, 0x17, -123, UTC - 5);
    check_row(read_page(0, 10000, UTC + 300, 1, 1), 0, 1, first_boot, 11, 0x17, -123, UTC - 5);

    set_failures = 1;
    assert(breath_archive_submit(12, 20000, 0x0b, -32768) == ESP_OK);
    assert(breath_archive_flush(50) == ESP_OK && set_calls == 3 && commit_calls == 2);
    commit_failures = 1;
    assert(breath_archive_submit(14, 21000, 1, 410) == ESP_OK);
    assert(breath_archive_flush(50) == ESP_OK && set_calls == 5 && commit_calls == 4);
    response_t page = read_page(0, 30000, 0, 3, 3);
    check_row(page, 1, 2, first_boot, 12, 0x0b, -32768, UTC + 10);
    check_row(page, 2, 3, first_boot, 14, 1, 410, UTC + 11);
}

static void test_reopen_timing(void)
{
    assert(breath_archive_init(second_boot) == ESP_OK);
    const response_t page = read_page(0, 4000, UTC + 900, 3, 3);
    check_row(page, 0, 1, first_boot, 11, 0x17, -123, UTC - 5);
    check_row(page, 1, 2, first_boot, 12, 0x0b, -32768, UTC + 10);
    check_row(page, 2, 3, first_boot, 14, 1, 410, UTC + 11);
    assert(breath_archive_submit(1, 8000, 1, 0) == ESP_OK && breath_archive_flush(50) == ESP_OK);
    check_row(read_page(3, 8000, 0, 4, 1), 0, 4, second_boot, 1, 1, 0, UTC + 904);
}

static void test_full_queue(void)
{
    assert(breath_archive_init(first_boot) == ESP_OK);
    pause_writes = true;
    for (uint32_t sequence = 1; sequence <= 16; ++sequence) {
        assert(breath_archive_submit(sequence, 0, 1, 0) == ESP_OK);
    }
    assert(breath_archive_submit(17, 0, 1, 0) == ESP_ERR_NO_MEM);
    assert(breath_archive_flush(3) == ESP_ERR_TIMEOUT && !set_calls && ticks == 3);
    pause_writes = false;
    assert(breath_archive_flush(2) == ESP_OK && set_calls == 16);
    read_page(16, 0, 0, 16, 0);
}

static void test_usb_capture_defers_archive_writes(void)
{
    assert(breath_archive_init(first_boot) == ESP_OK);
    assert(breath_archive_submit(11, 5000, 0x17, -123) == ESP_OK && breath_archive_flush(50) == ESP_OK);
    assert(set_calls == 1 && commit_calls == 1);

    const TickType_t before_reserve = ticks;
    assert(breath_archive_reserve_usb_capture());
    usb_capture_reserved = true;
    assert(!breath_archive_reserve_usb_capture() && ticks == before_reserve);

    assert(breath_archive_submit(12, 20000, 0x0b, -32768) == ESP_OK);
    drain();
    check_row(read_page(0, 20000, 0, 1, 1), 0, 1, first_boot, 11, 0x17, -123, 0);
    check_row(read_page(0, 20000, UTC + 10, 1, 1), 0, 1, first_boot, 11, 0x17, -123, UTC - 5);
    assert(breath_archive_submit(14, 21000, 1, 410) == ESP_OK);

    const TickType_t before_flush = ticks;
    assert(breath_archive_flush(3) == ESP_ERR_TIMEOUT && ticks - before_flush == 3);
    check_row(read_page(0, 22000, 0, 1, 1), 0, 1, first_boot, 11, 0x17, -123, UTC - 5);
    assert(set_calls == 1 && commit_calls == 1 && !anchor_set_calls && !anchor_commit_calls);

    usb_capture_reserved = false;
    breath_archive_release_usb_capture();
    // Let the ready worker run, without submitting a new record or flush barrier to wake it.
    drain();
    assert(set_calls == 3 && commit_calls == 3 && anchor_set_calls == 1 && anchor_commit_calls == 1);
    const response_t page = read_page(0, 22000, 0, 3, 3);
    check_row(page, 0, 1, first_boot, 11, 0x17, -123, UTC - 5);
    check_row(page, 1, 2, first_boot, 12, 0x0b, -32768, UTC + 10);
    check_row(page, 2, 3, first_boot, 14, 1, 410, UTC + 11);
    assert(breath_archive_flush(3) == ESP_OK);
    assert(set_calls == 3 && commit_calls == 3 && anchor_set_calls == 1 && anchor_commit_calls == 1);
}

static void test_active_archive_rejects_usb_capture(void)
{
    probe_capture_during_nvs = true;
    assert(breath_archive_init(first_boot) == ESP_OK && capture_rejections == 1);

    set_failures = 1;
    assert(breath_archive_submit(1, 5000, 1, 100) == ESP_OK);
    drain();
    assert(set_calls == 2 && commit_calls == 1 && capture_rejections == 4);

    check_row(read_page(0, 10000, UTC, 1, 1), 0, 1, first_boot, 1, 1, 100, UTC - 5);
    drain();
    assert(anchor_set_calls == 1 && anchor_commit_calls == 1 && capture_rejections == 6);

    // Failed acquisition inside NVS must leave the gate available when the write finishes.
    const TickType_t before_reserve = ticks;
    assert(breath_archive_reserve_usb_capture() && ticks == before_reserve);
    breath_archive_release_usb_capture();
}

static void check_wrapped_ring(void)
{
    uint32_t cursor = 45;
    while (cursor <= 300) {
        const response_t page = read_page(cursor == 45 ? 0 : cursor - 1, 0, 0, 300, 8);
        for (unsigned i = 0; i < 8; ++i, ++cursor) {
            check_row(page, i, cursor, first_boot, cursor * 2, 1, (int16_t)cursor, 0);
        }
    }
    read_page(300, 0, 0, 300, 0);
}

static void test_fill_ring(void)
{
    assert(breath_archive_init(first_boot) == ESP_OK);
    for (uint32_t event = 1; event <= 300; ++event) {
        assert(breath_archive_submit(event * 2, event * 1000, 1, (int16_t)event) == ESP_OK);
        drain();
    }
    assert(set_calls == 300 && commit_calls == 300);
    check_wrapped_ring();
}

static void seed(void)
{
    assert(breath_archive_init(first_boot) == ESP_OK);
    assert(breath_archive_submit(8, 5000, 1, 100) == ESP_OK && breath_archive_flush(50) == ESP_OK);
}

static void test_failed_write(const char *scenario)
{
    assert(breath_archive_init(second_boot) == ESP_OK);
    const bool failed_removal = strcmp(scenario, "fail-remove") == 0;
    if (failed_removal) {
        fail_remove = true;
    } else if (strcmp(scenario, "fail-write") == 0) {
        set_failures = 2;
    }
    assert(breath_archive_submit(2, 6000, 3, -100) == ESP_OK);
    const esp_err_t expected = failed_removal ? ESP_ERR_NVS_REMOVE_FAILED : ESP_FAIL;
    assert(breath_archive_flush(50) == expected);
    assert(set_calls == (failed_removal ? 1 : 2) && !commit_calls);
    check_row(read_page(0, 10000, 0, 1, 1), 0, 1, first_boot, 8, 1, 100, 0);
    assert(breath_archive_submit(3, 7000, 1, 0) == expected);
}

static void test_reopen_write(unsigned latest)
{
    assert(breath_archive_init(first_boot) == ESP_OK);
    response_t page = read_page(0, 10000, 0, latest, latest);
    check_row(page, 0, 1, first_boot, 8, 1, 100, 0);
    if (latest == 2) {
        check_row(page, 1, 2, second_boot, 2, 3, -100, 0);
    }
    assert(breath_archive_submit(9, 10000, 1, 0) == ESP_OK && breath_archive_flush(50) == ESP_OK);
    check_row(read_page(latest, 10000, 0, latest + 1, 1), 0, latest + 1, first_boot, 9, 1, 0, 0);
}

static void test_anchor_fault(const char *scenario)
{
    assert(breath_archive_init(first_boot) == ESP_OK);
    assert(breath_archive_submit(1, 5000, 1, 100) == ESP_OK && breath_archive_flush(50) == ESP_OK);
    if (strcmp(scenario, "anchor-transient") == 0) {
        anchor_failures = 1;
    }
    check_row(read_page(0, 10000, UTC, 1, 1), 0, 1, first_boot, 1, 1, 100, UTC - 5);
    assert(breath_archive_flush(50) == ESP_OK && set_calls == 1);
    assert(anchor_set_calls == (strcmp(scenario, "anchor-corrupt-store") == 0 ? 0 : 2));
    assert(breath_archive_submit(2, 20000, 1, -100) == ESP_OK && breath_archive_flush(50) == ESP_OK);
}

static void test_anchor_retry(bool flush_only, bool persistent)
{
    assert(breath_archive_init(first_boot) == ESP_OK);
    assert(breath_archive_submit(1, 5000, 1, 100) == ESP_OK && breath_archive_flush(50) == ESP_OK);
    anchor_failures = 2;
    fail_anchor_writes = persistent;
    check_row(read_page(0, 10000, UTC, 1, 1), 0, 1, first_boot, 1, 1, 100, UTC - 5);
    drain();
    assert(anchor_set_calls == 2);
    // Another time packet cannot replace the first clock or start a second worker wake.
    check_row(read_page(0, 12000, UTC + 3600, 1, 1), 0, 1, first_boot, 1, 1, 100, UTC - 5);
    vTaskDelay(1);
    assert(anchor_set_calls == 2);

    if (flush_only) {
        pause_writes = true;
        assert(breath_archive_flush(3) == ESP_ERR_TIMEOUT && anchor_set_calls == 2);
        pause_writes = false;
    } else {
        assert(breath_archive_submit(2, 20000, 1, -100) == ESP_OK);
    }
    assert(breath_archive_flush(50) == ESP_OK && set_calls == (flush_only ? 1 : 2));
    assert(anchor_set_calls == (persistent ? 4 : 3));
    assert(breath_archive_flush(50) == ESP_OK && anchor_set_calls == (persistent ? 4 : 3));
}

static void test_reopen_anchor(bool anchored, bool next_row)
{
    assert(breath_archive_init(second_boot) == ESP_OK);
    const unsigned count = next_row ? 2 : 1;
    const response_t page = read_page(0, 10000, 0, count, count);
    check_row(page, 0, 1, first_boot, 1, 1, 100, anchored ? UTC - 5 : 0);
    if (next_row) {
        check_row(page, 1, 2, first_boot, 2, 1, -100, UTC + 10);
    }
}

static void test_anchor_full_queue(void)
{
    assert(breath_archive_init(first_boot) == ESP_OK);
    assert(breath_archive_submit(1, 5000, 1, 100) == ESP_OK && breath_archive_flush(50) == ESP_OK);
    pause_writes = true;
    for (uint32_t sequence = 2; sequence <= 17; ++sequence) {
        assert(breath_archive_submit(sequence, 15000, 1, 0) == ESP_OK);
    }
    check_row(read_page(0, 10000, UTC, 1, 1), 0, 1, first_boot, 1, 1, 100, UTC - 5);
    assert(!anchor_set_calls);
    pause_writes = false;
    assert(breath_archive_flush(50) == ESP_OK && set_calls == 17 && anchor_set_calls == 1);
}

static void distinct_nonce(uint8_t nonce[8], unsigned id)
{
    memset(nonce, 0x49, 8);
    nonce[7] = id;
}

static void test_anchor_boot(void)
{
    const unsigned id = atoi(getenv("TOY_ARCHIVE_BOOT"));
    const uint32_t cursor = id == 10 ? 258 : id * 2 - 1;
    const uint32_t epoch = UTC + id * 1000;
    uint8_t nonce[8];
    distinct_nonce(nonce, id);
    assert(breath_archive_init(nonce) == ESP_OK);
    assert(breath_archive_submit(1, 5000, 1, 100) == ESP_OK && breath_archive_flush(50) == ESP_OK);
    check_row(read_page(cursor - 1, 10000, epoch, cursor, 1), 0, cursor, nonce, 1, 1, 100, epoch - 5);
    assert(breath_archive_flush(50) == ESP_OK && set_calls == 1);
    assert(anchor_set_calls == (id == 9 ? 0 : 1));
    assert(breath_archive_submit(2, 20000, 1, -100) == ESP_OK && breath_archive_flush(50) == ESP_OK);
}

static void check_anchor_registry(void)
{
    assert(breath_archive_init(first_boot) == ESP_OK);
    for (unsigned id = 1; id <= 9; ++id) {
        const uint32_t cursor = id * 2 - 1;
        const unsigned count = 19 - cursor < 8 ? 19 - cursor : 8;
        uint8_t nonce[8];
        distinct_nonce(nonce, id);
        const response_t page = read_page(cursor - 1, 10000, 0, 18, count);
        check_row(page, 0, cursor, nonce, 1, 1, 100, id == 9 ? 0 : UTC + id * 1000 - 5);
        check_row(page, 1, cursor + 1, nonce, 2, 1, -100, UTC + id * 1000 + 10);
    }
}

static void age_out_first_anchor(void)
{
    assert(breath_archive_init(second_boot) == ESP_OK);
    for (uint32_t sequence = 1; sequence <= 239; ++sequence) {
        assert(breath_archive_submit(sequence, sequence * 1000, 1, 0) == ESP_OK);
        drain();
    }
    const response_t page = read_page(0, 0, 0, 257, 8);
    uint8_t nonce[8];
    distinct_nonce(nonce, 2);
    check_row(page, 1, 3, nonce, 1, 1, 100, UTC + 2000 - 5);
}

static void check_new_and_old_anchors(void)
{
    assert(breath_archive_init(first_boot) == ESP_OK);
    uint8_t nonce[8];
    distinct_nonce(nonce, 3);
    check_row(read_page(4, 0, 0, 259, 8), 0, 5, nonce, 1, 1, 100, UTC + 3000 - 5);
    distinct_nonce(nonce, 10);
    const response_t page = read_page(257, 0, 0, 259, 2);
    check_row(page, 0, 258, nonce, 1, 1, 100, UTC + 10000 - 5);
    check_row(page, 1, 259, nonce, 2, 1, -100, UTC + 10000 + 10);
}

const char *esp_err_to_name(esp_err_t error)
{
    (void)error;
    return "test error";
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *scenario = argv[1];
    if (strcmp(scenario, "timing") == 0) {
        test_timing();
    } else if (strcmp(scenario, "reopen-timing") == 0) {
        test_reopen_timing();
    } else if (strcmp(scenario, "queue") == 0) {
        test_full_queue();
    } else if (strcmp(scenario, "usb-capture") == 0) {
        test_usb_capture_defers_archive_writes();
    } else if (strcmp(scenario, "usb-capture-during-write") == 0) {
        test_active_archive_rejects_usb_capture();
    } else if (strcmp(scenario, "anchor-cut") == 0 || strcmp(scenario, "anchor-transient") == 0 ||
               strcmp(scenario, "anchor-corrupt-store") == 0) {
        test_anchor_fault(scenario);
    } else if (strcmp(scenario, "anchor-retry") == 0 || strcmp(scenario, "anchor-retry-flush") == 0 ||
               strcmp(scenario, "anchor-permanent") == 0) {
        test_anchor_retry(strcmp(scenario, "anchor-retry-flush") == 0, strcmp(scenario, "anchor-permanent") == 0);
    } else if (strcmp(scenario, "anchor-queue") == 0) {
        test_anchor_full_queue();
    } else if (strcmp(scenario, "anchor-boot") == 0) {
        test_anchor_boot();
    } else if (strcmp(scenario, "anchor-check-full") == 0) {
        check_anchor_registry();
    } else if (strcmp(scenario, "anchor-age") == 0) {
        age_out_first_anchor();
    } else if (strcmp(scenario, "anchor-rolloff") == 0) {
        check_new_and_old_anchors();
    } else if (strcmp(scenario, "anchor-reopen-failed") == 0 || strcmp(scenario, "anchor-reopen-saved") == 0) {
        test_reopen_anchor(strcmp(scenario, "anchor-reopen-saved") == 0, true);
    } else if (strcmp(scenario, "anchor-cut-before") == 0 || strcmp(scenario, "anchor-cut-after") == 0) {
        test_reopen_anchor(strcmp(scenario, "anchor-cut-after") == 0, false);
    } else if (strcmp(scenario, "fill") == 0) {
        test_fill_ring();
    } else if (strcmp(scenario, "reopen-ring") == 0) {
        assert(breath_archive_init(second_boot) == ESP_OK);
        check_wrapped_ring();
        assert(breath_archive_submit(1, 500, 1, -30) == ESP_OK && breath_archive_flush(50) == ESP_OK);
        check_row(read_page(300, 1000, 0, 301, 1), 0, 301, second_boot, 1, 1, -30, 0);
    } else if (strcmp(scenario, "seed") == 0) {
        seed();
    } else if (strcmp(scenario, "reopen-old") == 0) {
        test_reopen_write(1);
    } else if (strcmp(scenario, "reopen-new") == 0) {
        test_reopen_write(2);
    } else if (strcmp(scenario, "corrupt") == 0) {
        assert(breath_archive_init(second_boot) == ESP_ERR_INVALID_RESPONSE);
        check_row(read_page(0, 10000, 0, 1, 1), 0, 1, first_boot, 8, 1, 100, 0);
        assert(breath_archive_submit(1, 10000, 1, 0) == ESP_ERR_INVALID_RESPONSE && !set_calls);
    } else if (strcmp(scenario, "cursor-limit") == 0) {
        assert(breath_archive_init(second_boot) == ESP_OK);
        check_row(read_page(UINT32_MAX - 1, 10000, 0, UINT32_MAX, 1), 0, UINT32_MAX, first_boot, 7, 1, 0, 0);
        assert(breath_archive_submit(1, 10000, 1, 0) == ESP_OK);
        assert(breath_archive_flush(50) == ESP_ERR_INVALID_STATE && !set_calls);
    } else {
        test_failed_write(scenario);
    }
    return 0;
}
