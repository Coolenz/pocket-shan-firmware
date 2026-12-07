#include <assert.h>
#include <setjmp.h>
#include <stdio.h>

#include "connectivity_ble.c"

static struct ble_npl_eventq host_events;
static int queue_id, task_id;
static TaskFunction_t worker_entry;
static stream_request_t pending;
static bool queued, on_host, replied;
static jmp_buf idle_worker;
static void (*before_notify)(void);
static unsigned flash_reads, sent_packets;
static unsigned advertising_stops;
static uint8_t last_flash_offset;
static uint16_t last_token;
static bool defer_startup;
static ble_advertising_start_fn *pending_startup;
static const struct ble_gatt_chr_def *canteen_write;
static uint32_t binary_session, canteen_session;
static const uint8_t factory_mac[] = {0x02, 0x23, 0x45, 0x67, 0x89, 0xab};

esp_err_t esp_efuse_mac_get_default(uint8_t *mac)
{
    assert(on_host);
    memcpy(mac, factory_mac, sizeof(factory_mac));
    return ESP_OK;
}

int xQueueOverwrite(QueueHandle_t queue, const void *entry)
{
    assert(on_host && queue == &queue_id);
    pending = *(const stream_request_t *)entry;
    queued = true;
    return pdPASS;
}

int xQueueReceive(QueueHandle_t queue, void *entry, TickType_t wait)
{
    assert(!on_host && queue == &queue_id && wait == portMAX_DELAY);
    if (!queued) {
        longjmp(idle_worker, 1);
    }
    *(stream_request_t *)entry = pending;
    queued = false;
    return pdTRUE;
}

static void drain_worker(void)
{
    assert(!on_host);
    if (setjmp(idle_worker) == 0) {
        worker_entry(NULL);
        assert(0 && "Worker must return to waiting for a request");
    }
}

uint16_t ble_att_mtu(uint16_t connection)
{
    assert(!on_host && connection == 7);
    return 23;
}

static esp_err_t read_window(const uint8_t *request, size_t length, uint8_t *data, size_t capacity, size_t *count)
{
    assert(!on_host && length == 9 && request[0] == 2 && request[1] == 1 && capacity == 4096);
    ++flash_reads;
    last_flash_offset = request[5];
    memset(data, last_flash_offset, 32);
    *count = 32;
    return ESP_OK;
}

int ble_hs_mbuf_to_flat(const struct os_mbuf *mbuf, void *buffer, size_t capacity, uint16_t *length)
{
    assert(on_host);
    if (mbuf->size > capacity) return BLE_HS_ENOMEM;
    memcpy(buffer, mbuf->bytes, mbuf->size);
    *length = mbuf->size;
    return 0;
}

struct os_mbuf *ble_hs_mbuf_from_flat(const void *data, size_t size)
{
    static struct os_mbuf packet;
    assert(on_host && size <= sizeof(packet.bytes));
    memcpy(packet.bytes, data, size);
    packet.size = size;
    return &packet;
}

int ble_gatts_notify_custom(uint16_t connection, uint16_t handle, struct os_mbuf *packet)
{
    assert(on_host && connection == 7 && handle == stream_handle && packet->size == 20);
    ++sent_packets;
    last_token = packet->bytes[0] | (uint16_t)packet->bytes[1] << 8;
    assert(packet->bytes[4] == last_flash_offset);
    return 0;
}

struct ble_npl_eventq *nimble_port_get_dflt_eventq(void) { return &host_events; }

void ble_npl_eventq_put(struct ble_npl_eventq *queue, struct ble_npl_event *event)
{
    assert(!on_host && queue == &host_events && !queue->event);
    queue->event = event;
}

TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &task_id; }
void xTaskNotifyGive(TaskHandle_t task)
{
    assert(on_host && task == &task_id && !replied);
    replied = true;
}

uint32_t ulTaskNotifyTake(int clear, TickType_t wait)
{
    assert(!on_host && clear == pdTRUE && wait == portMAX_DELAY && host_events.event);
    on_host = true;
    struct ble_npl_event *event = host_events.event;
    host_events.event = NULL;
    if (before_notify) {
        void (*callback)(void) = before_notify;
        before_notify = NULL;
        callback();
    }
    event->callback(event);
    on_host = false;
    assert(replied);
    replied = false;
    return 1;
}

void vTaskDelay(TickType_t delay) { assert(delay && !on_host); }
void ble_advertising_on_event(const struct ble_gap_event *event) { assert(on_host && event); }
void ble_advertising_reset(void) { assert(on_host); }

QueueHandle_t xQueueCreate(unsigned entries, size_t size)
{
    assert(entries == 1 && size == sizeof(stream_request_t));
    return &queue_id;
}

int xTaskCreate(TaskFunction_t task, const char *name, unsigned stack, void *arg, unsigned priority, TaskHandle_t *handle)
{
    assert(strcmp(name, "ble_audio") == 0 && stack && !arg && priority && handle);
    worker_entry = task;
    *handle = &task_id;
    return pdPASS;
}

EventGroupHandle_t xEventGroupCreateStatic(StaticEventGroup_t *storage) { *storage = 0; return storage; }

EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits)
{
    assert(on_host);
    StaticEventGroup_t *storage = group;
    return *storage |= bits;
}

EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t bits, int clear, int wait_all, TickType_t timeout)
{
    const StaticEventGroup_t *storage = group;
    assert(!clear && !wait_all && timeout);
    return *storage & bits;
}

void portENTER_CRITICAL(portMUX_TYPE *lock) { assert(!*lock); *lock = true; }
void portEXIT_CRITICAL(portMUX_TYPE *lock) { assert(*lock); *lock = false; }

int os_mbuf_append(struct os_mbuf *mbuf, const void *data, size_t size)
{
    assert(mbuf->size + size <= sizeof(mbuf->bytes));
    memcpy(mbuf->bytes + mbuf->size, data, size);
    mbuf->size += size;
    return 0;
}

void ble_npl_event_init(struct ble_npl_event *event, void (*callback)(struct ble_npl_event *), void *arg)
{
    assert(!arg);
    event->callback = callback;
}

int ble_gatts_add_svcs(const struct ble_gatt_svc_def *defs)
{
    if (defs[0].uuid == &canteen_ble_uuid()->u) {
        canteen_write = &defs[0].characteristics[1];
        assert(canteen_write->flags == BLE_GATT_CHR_F_WRITE);
        return 0;
    }
    assert(defs[0].characteristics[6].val_handle == &stream_handle);
    *defs[0].characteristics[6].val_handle = 17;
    return 0;
}

int ble_gatts_count_cfg(const struct ble_gatt_svc_def *defs) { assert(defs && defs[0].characteristics); return 0; }
int ble_advertising_init(const ble_uuid128_t *canteen, const ble_uuid128_t *toy, ble_gap_event_fn *callback)
{
    assert(canteen && toy && callback == on_gap_event);
    return 0;
}

void ble_advertising_sync(uint8_t type, ble_advertising_start_fn *complete)
{
    assert(on_host && type == 1);
    if (defer_startup) {
        assert(complete);
        pending_startup = complete;
    } else if (complete) {
        complete(0);
    }
}

int ble_gap_adv_stop(void)
{
    assert(on_host);
    ++advertising_stops;
    return 0;
}
int ble_hs_id_infer_auto(int privacy, uint8_t *type) { assert(!privacy); *type = 1; return 0; }
int ble_hs_util_ensure_addr(int privacy) { assert(!privacy); return 0; }
int ble_svc_gap_device_name_set(const char *name) { assert(strcmp(name, "Zhihu-S3") == 0); return 0; }
void ble_svc_gap_init(void) {}
void ble_svc_gatt_init(void) {}
void ble_store_config_init(void) {}
void ble_gatts_chr_updated(uint16_t handle) { assert(handle); }
void test_ble_log(const char *tag, const char *message, ...) { assert(tag && message); }
esp_err_t nimble_port_init(void) { return ESP_OK; }
esp_err_t nimble_port_deinit(void) { assert(0 && "Startup should not fail"); return ESP_FAIL; }
void nimble_port_run(void) { assert(0 && "The fixture pumps the host event queue"); }
void nimble_port_freertos_deinit(void) { assert(0 && "Startup should not fail"); }
void vTaskDelete(TaskHandle_t task) { (void)task; assert(0 && "Startup should not fail"); }
void vQueueDelete(QueueHandle_t queue) { (void)queue; assert(0 && "Startup should not fail"); }
struct ble_hs_callbacks ble_hs_cfg;

void nimble_port_freertos_init(TaskFunction_t host)
{
    assert(host && ble_hs_cfg.sync_cb && !on_host);
    on_host = true;
    ble_hs_cfg.sync_cb();
    on_host = false;
}

static esp_err_t control(const uint8_t *packet, size_t size, uint32_t session)
{
    assert(on_host && size == 2 && packet[0] == 1 && packet[1] == 3 && session != 0);
    binary_session = session;
    return ESP_OK;
}

static esp_err_t canteen(const uint8_t *packet, size_t size, uint32_t session)
{
    assert(on_host && size == 4 && memcmp(packet, "WAIT", 4) == 0 && session != 0);
    canteen_session = session;
    return ESP_OK;
}

static esp_err_t query_history(const uint8_t *packet, size_t size, uint8_t *reply, size_t capacity, size_t *written)
{
    assert(on_host && capacity == BREATH_REPLAY_MAX_BYTES);
    if (size != 5 || packet[0] != 1) return ESP_ERR_INVALID_ARG;
    memset(reply, 0xab, 14);
    *written = 14;
    return ESP_OK;
}

static esp_err_t query_archive(const uint8_t *packet, size_t size, uint8_t *reply, size_t capacity, size_t *written)
{
    static const uint8_t request[] = {1, 0x78, 0x56, 0x34, 0x12, 0x04, 0x03, 0x02, 0x01};
    assert(on_host && capacity == 190);
    if (size != sizeof(request) || memcmp(packet, request, size) != 0) return ESP_ERR_INVALID_ARG;
    memset(reply, 0x12, capacity);
    reply[0] = 1;
    reply[1] = 8;
    *written = capacity;
    return ESP_OK;
}

static void connect(uint16_t connection)
{
    struct ble_gap_event event = { .type = BLE_GAP_EVENT_CONNECT, .connect = {.conn_handle = connection} };
    assert(on_host && on_gap_event(&event, NULL) == 0);
}

static void disconnect(uint16_t connection)
{
    struct ble_gap_event event = { .type = BLE_GAP_EVENT_DISCONNECT, .disconnect = {.conn = {.conn_handle = connection}} };
    assert(on_host && on_gap_event(&event, NULL) == 0);
}

static void check_control_sessions(void)
{
    assert(canteen_write && canteen_write->access_cb);
    struct os_mbuf stop = { .bytes = {1, 3}, .size = 2 };
    struct ble_gatt_access_ctxt binary = { .om = &stop };
    struct os_mbuf wait = {.bytes = "WAIT", .size = 4};
    struct ble_gatt_access_ctxt text = { .om = &wait };

    connect(7);
    // A text-only client does not have to subscribe to or write a binary characteristic.
    assert(canteen_write->access_cb(7, 0, &text, NULL) == 0);
    const uint32_t first = canteen_session;
    assert(first != 0 && first == connectivity_ble_control_session() && binary_session == 0);
    assert(write_command(7, 0, &binary, NULL) == 0 && binary_session == first);
    assert(canteen_write->access_cb(8, 0, &text, NULL) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(write_command(8, 0, &binary, NULL) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);

    disconnect(7);
    assert(!connectivity_ble_control_session());
    assert(canteen_write->access_cb(7, 0, &text, NULL) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(write_command(7, 0, &binary, NULL) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);

    connect(7);
    assert(canteen_write->access_cb(7, 0, &text, NULL) == 0);
    assert(canteen_session != first && binary_session == first);
    assert(write_command(7, 0, &binary, NULL) == 0 && binary_session == canteen_session);
    const struct ble_gatt_chr_def *feed = &services[0].characteristics[16];
    assert(BLE_UUID128(feed->uuid)->value[0] == 0x11);
    assert(feed->flags == (BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY));
    const uint8_t feed_status[] = {1, 2, 0x44, 0x33, 0x22, 0x11};
    connectivity_ble_publish(CONNECTIVITY_BLE_FEED_STATUS, feed_status, sizeof(feed_status));
    struct os_mbuf feed_value = {0};
    struct ble_gatt_access_ctxt feed_read = { .op = BLE_GATT_ACCESS_OP_READ_CHR, .om = &feed_value };
    assert(feed->access_cb(7, 0, &feed_read, feed->arg) == 0 && feed_value.size == sizeof(feed_status));
    assert(memcmp(feed_value.bytes, feed_status, sizeof(feed_status)) == 0);
    disconnect(7);
}

static void check_audio_status_characteristics(void)
{
    const struct ble_gatt_chr_def *legacy = &services[0].characteristics[4];
    const struct ble_gatt_chr_def *extended = &services[0].characteristics[18];
    assert(BLE_UUID128(legacy->uuid)->value[0] == 0x05);
    assert(BLE_UUID128(extended->uuid)->value[0] == 0x13);
    assert(legacy->flags == (BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY));
    assert(extended->flags == (BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY));
    const uint8_t legacy_status[16] = {1, 0x79, 2, 0, 3, 2, 1, 0, 2};
    const uint8_t extended_status[20] = {1, 0x31, 2, 0, 3, 2, 1, 0, 2, 0, 0, 0, 1, 1, 0, 0, 3};
    connectivity_ble_publish(CONNECTIVITY_BLE_AUDIO_STATUS, legacy_status, sizeof(legacy_status));
    connectivity_ble_publish(CONNECTIVITY_BLE_AUDIO_STATUS_EXTENDED, extended_status, sizeof(extended_status));

    const struct ble_gatt_chr_def *chars[] = {legacy, extended};
    const uint8_t *expected[] = {legacy_status, extended_status};
    const size_t sizes[] = {sizeof(legacy_status), sizeof(extended_status)};
    connect(7);
    for (size_t i = 0; i < sizeof(chars) / sizeof(chars[0]); ++i) {
        struct os_mbuf value = {0};
        struct ble_gatt_access_ctxt read = { .op = BLE_GATT_ACCESS_OP_READ_CHR, .om = &value };
        assert(chars[i]->access_cb(7, 0, &read, chars[i]->arg) == 0);
        assert(value.size == sizes[i] && memcmp(value.bytes, expected[i], sizes[i]) == 0);
    }
    disconnect(7);
}

static void check_history_transfer_sessions(void)
{
    const struct ble_gatt_chr_def *replay = &services[0].characteristics[10];
    const struct ble_gatt_chr_def *archive = &services[0].characteristics[17];
    assert(BLE_UUID128(replay->uuid)->value[0] == 0x0b);
    assert(BLE_UUID128(archive->uuid)->value[0] == 0x12);
    assert(archive->flags == (BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE));
    struct os_mbuf history_query = { .bytes = {1, 0, 0, 0, 0}, .size = 5 };
    struct os_mbuf archive_query = { .bytes = {1, 0x78, 0x56, 0x34, 0x12, 4, 3, 2, 1}, .size = 9 };
    struct os_mbuf reply = {0};
    struct ble_gatt_access_ctxt read = { .op = BLE_GATT_ACCESS_OP_READ_CHR, .om = &reply };
    struct ble_gatt_access_ctxt write = { .op = 1, .om = &archive_query };
    assert(archive->access_cb(7, 0, &write, archive->arg) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    connect(7);
    assert(archive->access_cb(7, 0, &read, archive->arg) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(archive->access_cb(7, 0, &write, archive->arg) == 0);
    assert(archive->access_cb(8, 0, &read, archive->arg) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(replay->access_cb(7, 0, &read, replay->arg) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    write.om = &history_query;
    assert(replay->access_cb(7, 0, &write, replay->arg) == 0);
    assert(archive->access_cb(7, 0, &read, archive->arg) == 0);
    assert(reply.size == 190 && reply.bytes[0] == 1 && reply.bytes[1] == 8 && reply.bytes[189] == 0x12);
    reply.size = 0;
    assert(archive->access_cb(7, 0, &write, archive->arg) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(archive->access_cb(7, 0, &read, archive->arg) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(replay->access_cb(7, 0, &read, replay->arg) == 0 && reply.size == 14 && reply.bytes[0] == 0xab);
    write.om = &archive_query;
    assert(archive->access_cb(7, 0, &write, archive->arg) == 0);
    disconnect(7);
    connect(7);
    assert(!breath_replay_reply.session && !breath_archive_reply.session);
    assert(archive->access_cb(7, 0, &read, archive->arg) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(replay->access_cb(7, 0, &read, replay->arg) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    disconnect(7);
}

static void check_usb_identity(void)
{
    const struct ble_gatt_chr_def *identity = &services[0].characteristics[21];
    assert(BLE_UUID128(identity->uuid)->value[0] == 0x16);
    assert(identity->flags == BLE_GATT_CHR_F_READ);
    struct os_mbuf value = {0};
    struct ble_gatt_access_ctxt read = { .op = BLE_GATT_ACCESS_OP_READ_CHR, .om = &value };
    assert(identity->access_cb(7, 0, &read, identity->arg) == 0);
    assert(value.size == sizeof(factory_mac) && memcmp(value.bytes, factory_mac, sizeof(factory_mac)) == 0);
}

static void subscribe(uint16_t connection, bool notify)
{
    struct ble_gap_event event = { .type = BLE_GAP_EVENT_SUBSCRIBE,
        .subscribe = {.attr_handle = stream_handle, .conn_handle = connection, .cur_notify = notify, .prev_notify = !notify},
    };
    assert(on_host && on_gap_event(&event, NULL) == 0);
}

static int request(uint16_t connection, uint16_t token, uint32_t offset, uint8_t id, size_t size)
{
    struct os_mbuf bytes = {
        .bytes = {2, id, 0, 0, 0, offset, offset >> 8, offset >> 16, offset >> 24, token, token >> 8}, .size = size,
    };
    struct ble_gatt_access_ctxt access = { .om = &bytes };
    assert(on_host);
    return stream_request(connection, stream_handle, &access, NULL);
}

static void retry_during_notify(void)
{
    assert(request(7, 4, 32, 1, 11) == 0);
}

static void reconnect_during_notify(void)
{
    disconnect(7);
    connect(7);
    assert(request(7, 6, 48, 1, 11) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    subscribe(7, true);
    assert(request(7, 6, 48, 1, 11) == 0);
}

static void unsubscribe_during_notify(void)
{
    subscribe(7, false);
    assert(request(7, 9, 7, 1, 11) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
}

int main(void)
{
    defer_startup = true;
    assert(connectivity_ble_start("Zhihu-S3", control, read_window, query_history, query_archive, canteen) == ESP_ERR_TIMEOUT);
    assert(pending_startup && !startup_events);
    on_host = true;
    pending_startup(0);
    assert(advertising_stops == 1 && !startup_events);
    on_host = false;
    defer_startup = false;
    assert(connectivity_ble_start("Zhihu-S3", control, read_window, query_history, query_archive, canteen) == ESP_OK);
    assert(worker_entry && stream_notify_event.callback == notify_stream_on_host);
    on_host = true;
    check_control_sessions();
    check_audio_status_characteristics();
    check_history_transfer_sessions();
    check_usb_identity();
    connect(7);
    subscribe(7, true);
    assert(request(7, 1, 1, 1, 11) == 0);
    const unsigned first_epoch = pending.epoch;
    assert(request(7, 2, 2, 1, 10) == BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN);
    assert(request(7, 2, 2, 0, 11) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(request(7, 2, UINT32_C(0x80000000), 1, 11) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(request(8, 2, 2, 1, 11) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(pending.token == 1 && pending.epoch == first_epoch && stream_request_current(&pending));
    assert(request(7, 2, 16, 1, 11) == 0);
    on_host = false;
    drain_worker();
    assert(flash_reads == 1 && last_flash_offset == 16 && sent_packets == 2 && last_token == 2);

    on_host = true;
    assert(request(7, 3, 24, 1, 11) == 0);
    before_notify = retry_during_notify;
    on_host = false;
    drain_worker();
    assert(flash_reads == 3 && last_flash_offset == 32 && sent_packets == 4 && last_token == 4);

    on_host = true;
    assert(request(7, 5, 40, 1, 11) == 0);
    before_notify = reconnect_during_notify;
    on_host = false;
    drain_worker();
    assert(flash_reads == 5 && last_flash_offset == 48 && sent_packets == 6 && last_token == 6);

    on_host = true;
    assert(request(7, 7, 56, 1, 11) == 0);
    on_host_reset(0);
    assert(!connectivity_ble_control_session() && request(7, 8, 64, 1, 11) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    on_host = false;
    drain_worker();
    assert(flash_reads == 5 && sent_packets == 6);

    on_host = true;
    connect(7);
    subscribe(7, true);
    assert(request(7, 8, 64, 1, 11) == 0);
    before_notify = unsubscribe_during_notify;
    on_host = false;
    drain_worker();
    assert(flash_reads == 6 && sent_packets == 6);
    puts("BLE stream and control passed: latest windows, malformed retries, standalone text clients and recycled handle isolation");
    return 0;
}
