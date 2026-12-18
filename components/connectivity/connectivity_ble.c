#include "connectivity_ble.h"
#include "ble_advertising.h"
#include "canteen_ble.h"

#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_att.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

enum {
    BLE_NAME_MAX_LEN = 8,  // Flags, a 128-bit service UUID, and a complete local name fit in 31 bytes.
    BLE_START_PENDING = 0,
    BLE_START_READY = BIT0,
    BLE_START_FAILED = BIT1,
    BLE_HOST_PARKED = BIT2,
    BLE_HOST_RUN = BIT3,
    STREAM_WINDOW_SIZE = 4096,
    STREAM_HEADER_SIZE = 4,
    STREAM_READ_SIZE = 9,
    STREAM_REQUEST_SIZE = 11,
    LIVE_HEADER_SIZE = 9,
    LIVE_BUFFER_SIZE = 4096, // About one second at 32 kbit/s. Flash remains authoritative.
    BREATH_REPLAY_MAX_BYTES = 128,
    BREATH_ARCHIVE_MAX_BYTES = 190,
};

typedef struct {
    uint8_t *data;
    size_t capacity, size;
    uint32_t session;
    connectivity_ble_transfer_t query;
} query_reply_t;

static const char *TAG = "connectivity_ble";
static StaticEventGroup_t startup_events;
static EventGroupHandle_t startup;
static atomic_uint startup_outcome;
static connectivity_ble_control_t receive_command;
static connectivity_ble_control_t receive_canteen;
static char saved_name[BLE_NAME_MAX_LEN + 1];
static portMUX_TYPE lifecycle_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t last_activity_us;
static unsigned users;
static bool closing = true;
static bool host_created, port_loaded;
static esp_err_t port_error;
static atomic_bool stopping;

// This gate protects the lifetime of the NPL objects, not the payloads. Never hold
// a spinlock while calling a command handler, waiting on the radio or accessing flash.
static bool enter_radio(void)
{
    portENTER_CRITICAL(&lifecycle_lock);
    const bool allowed = !closing;
    if (allowed) ++users;
    portEXIT_CRITICAL(&lifecycle_lock);
    return allowed;
}

static void leave_radio(bool activity)
{
    portENTER_CRITICAL(&lifecycle_lock);
    if (activity) last_activity_us = esp_timer_get_time();
    --users;
    portEXIT_CRITICAL(&lifecycle_lock);
}

static void open_radio(void)
{
    portENTER_CRITICAL(&lifecycle_lock);
    last_activity_us = esp_timer_get_time();
    closing = false;
    portEXIT_CRITICAL(&lifecycle_lock);
}

static esp_err_t guarded_command(connectivity_ble_control_t handler, const uint8_t *packet,
                                 size_t size, uint32_t session)
{
    if (!enter_radio()) return ESP_ERR_INVALID_STATE;
    const esp_err_t result = handler(packet, size, session);
    leave_radio(result == ESP_OK);
    return result;
}

static esp_err_t canteen_write_guard(const uint8_t *packet, size_t size, uint32_t session)
{
    return guarded_command(receive_canteen, packet, size, session);
}
static uint16_t control_connection = BLE_HS_CONN_HANDLE_NONE;
static uint32_t control_sequence;
static atomic_uint control_session;
static uint8_t transfer_data[CONNECTIVITY_BLE_TRANSFER_MAX];
static uint8_t breath_replay_data[BREATH_REPLAY_MAX_BYTES];
static uint8_t breath_archive_data[BREATH_ARCHIVE_MAX_BYTES];
static query_reply_t audio_reply = { .data = transfer_data, .capacity = sizeof(transfer_data) };
static query_reply_t breath_replay_reply = { .data = breath_replay_data, .capacity = sizeof(breath_replay_data) };
static query_reply_t breath_archive_reply = { .data = breath_archive_data, .capacity = sizeof(breath_archive_data) };
static uint16_t stream_handle, stream_owner = BLE_HS_CONN_HANDLE_NONE;
static atomic_uint stream_epoch;
static uint16_t live_handle;
static portMUX_TYPE live_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t live_buffer[LIVE_BUFFER_SIZE];
static struct {
    uint16_t connection;
    unsigned epoch;
    uint32_t id, head, tail; // Absolute file offsets. The unread interval is [head, tail).
} live = { .connection = BLE_HS_CONN_HANDLE_NONE };
static QueueHandle_t stream_requests;
static uint8_t stream_buffer[STREAM_WINDOW_SIZE];
static struct ble_npl_event stream_notify_event;
static portMUX_TYPE packet_lock = portMUX_INITIALIZER_UNLOCKED;
static uint16_t value_handles[CONNECTIVITY_BLE_CHANNEL_COUNT];
static struct {
    uint8_t bytes[CONNECTIVITY_BLE_PACKET_MAX];
    size_t length;
} packets[CONNECTIVITY_BLE_CHANNEL_COUNT];

static int on_gap_event(struct ble_gap_event *event, void *arg);
void ble_store_config_init(void);

typedef struct {
    uint8_t packet[STREAM_READ_SIZE];
    uint16_t connection, token;
    unsigned epoch;
    bool live;
} stream_request_t;

// One send at a time. The worker retains the request and bytes until the host task replies.
static struct {
    const stream_request_t *request;
    const uint8_t *packet;
    size_t size;
    TaskHandle_t waiter;
    int result;
} stream_notification;

// a0f11ea0-4c10-47b9-93b3-5f44ad010000, then 0001 through 001a.
#define TOY_UUID(number) BLE_UUID128_DECLARE(number, 0x00, 0x01, 0xad, 0x44, 0x5f, 0xb3, 0x93, \
                                            0xb9, 0x47, 0x10, 0x4c, 0xa0, 0x1e, 0xf1, 0xa0)

uint32_t connectivity_ble_control_session(void)
{
    return atomic_load_explicit(&control_session, memory_order_relaxed);
}

uint32_t connectivity_ble_session_for_connection(uint16_t connection)
{
    return connection == control_connection ? connectivity_ble_control_session() : 0;
}

static int write_command(uint16_t connection, uint16_t attribute, struct ble_gatt_access_ctxt *context, void *arg)
{
    const uint32_t session = connectivity_ble_session_for_connection(connection);
    if (session == 0) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    uint8_t bytes[CONNECTIVITY_BLE_PACKET_MAX];
    uint16_t length;
    if (ble_hs_mbuf_to_flat(context->om, bytes, sizeof(bytes), &length) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    const esp_err_t result = guarded_command(receive_command, bytes, length, session);
    if (result == ESP_OK) {
        return 0;
    }
    return result == ESP_ERR_NO_MEM ? BLE_ATT_ERR_INSUFFICIENT_RES : BLE_ATT_ERR_VALUE_NOT_ALLOWED;
}

static int read_packet(uint16_t connection, uint16_t attribute, struct ble_gatt_access_ctxt *context, void *arg)
{
    const size_t channel = (uintptr_t)arg;
    uint8_t bytes[CONNECTIVITY_BLE_PACKET_MAX];
    portENTER_CRITICAL(&packet_lock);
    const size_t length = packets[channel].length;
    memcpy(bytes, packets[channel].bytes, length);
    portEXIT_CRITICAL(&packet_lock);
    return os_mbuf_append(context->om, bytes, length) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int read_audio_catalog_version(uint16_t connection, uint16_t attribute,
                                      struct ble_gatt_access_ctxt *context, void *arg)
{
    static const uint8_t version = 1;
    return os_mbuf_append(context->om, &version, sizeof(version)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int read_usb_identity(uint16_t connection, uint16_t attribute,
                             struct ble_gatt_access_ctxt *context, void *arg)
{
    // Native USB Serial/JTAG uses the factory base MAC as its serial number.
    uint8_t mac[6];
    if (esp_efuse_mac_get_default(mac) != ESP_OK) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return os_mbuf_append(context->om, mac, sizeof(mac)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int run_query(uint16_t connection, struct ble_gatt_access_ctxt *context, void *arg)
{
    query_reply_t *reply = arg;
    const uint32_t session = connectivity_ble_session_for_connection(connection);
    if (session == 0) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    if (context->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (session != reply->session) {
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        }
        return os_mbuf_append(context->om, reply->data, reply->size) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    uint8_t request[CONNECTIVITY_BLE_PACKET_MAX];
    uint16_t length;
    reply->session = 0;
    if (ble_hs_mbuf_to_flat(context->om, request, sizeof(request), &length) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (reply->query(request, length, reply->data, reply->capacity, &reply->size) != ESP_OK ||
        reply->size > reply->capacity) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    reply->session = session;
    return 0;
}

static int query_access(uint16_t connection, uint16_t attribute, struct ble_gatt_access_ctxt *context, void *arg)
{
    if (!enter_radio()) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    const int result = run_query(connection, context, arg);
    leave_radio(result == 0);
    return result;
}

static int stream_request(uint16_t connection, uint16_t attribute, struct ble_gatt_access_ctxt *context, void *arg)
{
    if (connection != stream_owner || connection != control_connection || connection == BLE_HS_CONN_HANDLE_NONE) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    uint8_t command[STREAM_REQUEST_SIZE];
    uint16_t length;
    if (ble_hs_mbuf_to_flat(context->om, command, sizeof(command), &length) != 0 ||
        length != sizeof(command) || command[0] != 2) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    // ID zero and offsets above the signed file seek range can never be read.
    if (!(command[1] | command[2] | command[3] | command[4]) || (command[8] & 0x80u)) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    if (!enter_radio()) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    stream_request_t request = {
        .connection = connection, .token = command[9] | (uint16_t)command[10] << 8,
        .epoch = atomic_fetch_add_explicit(&stream_epoch, 1, memory_order_relaxed) + 1,
    };
    memcpy(request.packet, command, sizeof(request.packet));
    // A retry supersedes any pending window. Overwrite always succeeds on this single-entry queue.
    xQueueOverwrite(stream_requests, &request);
    leave_radio(true);
    return 0;
}

static bool stream_request_current(const stream_request_t *request)
{
    if (request->live) {
        portENTER_CRITICAL(&live_lock);
        const bool current = live.epoch == request->epoch && live.connection == request->connection;
        portEXIT_CRITICAL(&live_lock);
        return current;
    }
    return atomic_load_explicit(&stream_epoch, memory_order_relaxed) == request->epoch;
}

static void notify_stream_on_host(struct ble_npl_event *event)
{
    (void)event;
    const stream_request_t *request = stream_notification.request;
    int result = BLE_HS_ENOTCONN;
    // GAP events and transport decisions both run on the host task. A reused handle cannot revive an old send.
    if (stream_request_current(request) && control_connection == request->connection &&
        (request->live || stream_owner == request->connection)) {
        struct os_mbuf *mbuf = ble_hs_mbuf_from_flat(stream_notification.packet, stream_notification.size);
        const uint16_t handle = request->live ? live_handle : stream_handle;
        result = mbuf ? ble_gatts_notify_custom(request->connection, handle, mbuf) : BLE_HS_ENOMEM;
    }
    stream_notification.result = result;
    xTaskNotifyGive(stream_notification.waiter);
}

static bool send_notification(const stream_request_t *request, const uint8_t *packet, size_t size)
{
    const unsigned attempts = request->live ? 10 : 100;
    for (unsigned attempt = 0; attempt < attempts; ++attempt) {
        if (!stream_request_current(request)) {
            return false;
        }
        stream_notification.request = request;
        stream_notification.packet = packet;
        stream_notification.size = size;
        stream_notification.waiter = xTaskGetCurrentTaskHandle();
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &stream_notify_event);
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const int result = stream_notification.result;
        if (result == 0) {
            return true;
        }
        if (result != BLE_HS_ENOMEM && result != BLE_HS_EBUSY && result != BLE_HS_EAGAIN) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

static bool send_stream(const stream_request_t *request, uint16_t offset, const uint8_t *data, size_t count)
{
    uint8_t packet[BLE_ATT_MTU_MAX];
    packet[0] = request->token;
    packet[1] = request->token >> 8;
    packet[2] = offset;
    packet[3] = offset >> 8;
    if (count != 0) {
        memcpy(packet + STREAM_HEADER_SIZE, data, count);
    }
    return send_notification(request, packet, STREAM_HEADER_SIZE + count);
}

static void update_live_owner(uint16_t connection)
{
    portENTER_CRITICAL(&live_lock);
    ++live.epoch;
    live.connection = connection;
    live.head = live.tail = 0;
    live.id = 0;
    portEXIT_CRITICAL(&live_lock);
}

// The ATT notification has a 3-byte envelope. Even with a 517-byte MTU, a GATT value is at most 512 bytes.
static uint16_t notification_capacity(uint16_t connection)
{
    const uint16_t mtu = ble_att_mtu(connection);
    if (mtu <= 3) {
        return 0;
    }
    return mtu - 3 < CONNECTIVITY_BLE_TRANSFER_MAX ? mtu - 3 : CONNECTIVITY_BLE_TRANSFER_MAX;
}

void connectivity_ble_offer_audio(uint32_t id, uint32_t offset, const uint8_t *data, size_t length)
{
    if (!id || !data || !length || length > UINT32_MAX - offset || !enter_radio()) {
        return;
    }
    size_t accepted = 0;
    portENTER_CRITICAL(&live_lock);
    if (live.connection != BLE_HS_CONN_HANDLE_NONE) {
        const bool new_clip = !offset || live.id != id;
        if (new_clip) {
            // Starting a new clip also cancels an in-flight packet from a failed capture with a reused ID.
            ++live.epoch;
            live.id = id;
        }
        if (new_clip || live.head == live.tail) {
            live.head = live.tail = offset;
        }
        // Preserve an already queued prefix on overflow. Once drained, resume at the actual file offset.
        if (live.tail == offset) {
            const size_t room = LIVE_BUFFER_SIZE - (live.tail - live.head);
            accepted = length < room ? length : room;
            const size_t index = offset % LIVE_BUFFER_SIZE;
            const size_t first = accepted < LIVE_BUFFER_SIZE - index ? accepted : LIVE_BUFFER_SIZE - index;
            memcpy(live_buffer + index, data, first);
            memcpy(live_buffer, data + first, accepted - first);
            live.tail += accepted;
        }
    }
    portEXIT_CRITICAL(&live_lock);
    if (accepted) {
        // A pending window already wakes the worker. Never overwrite it or wait on BLE from the encoder.
        const stream_request_t wake = { .live = true };
        xQueueSend(stream_requests, &wake, 0);
    }
    leave_radio(accepted != 0);
}

static bool pump_live_audio(void)
{
    portENTER_CRITICAL(&live_lock);
    const bool pending = live.head != live.tail;
    const stream_request_t request = { .live = true, .epoch = live.epoch, .connection = live.connection };
    portEXIT_CRITICAL(&live_lock);
    if (!pending) {
        return false;
    }

    const uint16_t limit = notification_capacity(request.connection);
    if (limit <= LIVE_HEADER_SIZE) {
        return false;
    }
    uint8_t packet[CONNECTIVITY_BLE_TRANSFER_MAX] = {1};
    portENTER_CRITICAL(&live_lock);
    if (request.epoch != live.epoch) {
        portEXIT_CRITICAL(&live_lock);
        return true;
    }
    for (unsigned i = 0; i < 4; ++i) {
        packet[1 + i] = live.id >> (8 * i);
        packet[5 + i] = live.head >> (8 * i);
    }
    const size_t available = live.tail - live.head;
    const size_t room = limit - LIVE_HEADER_SIZE;
    const size_t count = available < room ? available : room;
    const size_t index = live.head % LIVE_BUFFER_SIZE;
    const size_t first = count < LIVE_BUFFER_SIZE - index ? count : LIVE_BUFFER_SIZE - index;
    memcpy(packet + LIVE_HEADER_SIZE, live_buffer + index, first);
    memcpy(packet + LIVE_HEADER_SIZE + first, live_buffer, count - first);
    live.head += count;
    portEXIT_CRITICAL(&live_lock);

    // Bounded retries. A missing packet is recoverable by its absolute offset once the clip is committed.
    send_notification(&request, packet, LIVE_HEADER_SIZE + count);
    return true;
}

static void stream_task(void *arg)
{
    stream_request_t request;
    for (;;) {
        if (xQueueReceive(stream_requests, &request, 0) != pdTRUE) {
            if (enter_radio()) {
                const bool pumped = pump_live_audio();
                leave_radio(pumped);
                if (pumped) continue;
            }
            xQueueReceive(stream_requests, &request, portMAX_DELAY);
        }
        if (request.live || !enter_radio()) {
            continue;
        }
        if (!stream_request_current(&request)) {
            leave_radio(false);
            continue;
        }
        const uint16_t limit = notification_capacity(request.connection);
        if (limit <= STREAM_HEADER_SIZE || !stream_request_current(&request)) {
            leave_radio(false);
            continue;
        }
        const uint16_t room = limit - STREAM_HEADER_SIZE;
        size_t count;
        const esp_err_t error = audio_reply.query(request.packet, sizeof(request.packet), stream_buffer,
                                                 sizeof(stream_buffer), &count);
        if (error != ESP_OK || count == 0 || count > sizeof(stream_buffer)) {
            send_stream(&request, UINT16_MAX, NULL, 0);
            leave_radio(true);
            continue;
        }
        for (size_t offset = 0; offset < count;) {
            const size_t n = count - offset < room ? count - offset : room;
            if (!send_stream(&request, offset, stream_buffer + offset, n)) {
                break;
            }
            offset += n;
        }
        leave_radio(true);
    }
}

static int live_notify_only(uint16_t connection, uint16_t attribute, struct ble_gatt_access_ctxt *context, void *arg)
{
    return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
}

static const struct ble_gatt_svc_def services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = TOY_UUID(0x00),
        .characteristics = (const struct ble_gatt_chr_def[]) {
            { .uuid = TOY_UUID(0x01), .flags = BLE_GATT_CHR_F_WRITE, .access_cb = write_command },
            { .uuid = TOY_UUID(0x02), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_STATE,
              .val_handle = &value_handles[CONNECTIVITY_BLE_STATE] },
            { .uuid = TOY_UUID(0x03), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_BREATH,
              .val_handle = &value_handles[CONNECTIVITY_BLE_BREATH] },
            { .uuid = TOY_UUID(0x04), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_DIAGNOSTICS,
              .val_handle = &value_handles[CONNECTIVITY_BLE_DIAGNOSTICS] },
            { .uuid = TOY_UUID(0x05), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_AUDIO_STATUS,
              .val_handle = &value_handles[CONNECTIVITY_BLE_AUDIO_STATUS] },
            { .uuid = TOY_UUID(0x06), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
              .access_cb = query_access, .arg = &audio_reply },
            { .uuid = TOY_UUID(0x07), .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = stream_request, .val_handle = &stream_handle },
            { .uuid = TOY_UUID(0x08), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_PERIPHERALS,
              .val_handle = &value_handles[CONNECTIVITY_BLE_PERIPHERALS] },
            { .uuid = TOY_UUID(0x09), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_AUDIO_DELETE,
              .val_handle = &value_handles[CONNECTIVITY_BLE_AUDIO_DELETE] },
            { .uuid = TOY_UUID(0x0a), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_BREATH_OBSERVATION,
              .val_handle = &value_handles[CONNECTIVITY_BLE_BREATH_OBSERVATION] },
            { .uuid = TOY_UUID(0x0b), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
              .access_cb = query_access, .arg = &breath_replay_reply },
            { .uuid = TOY_UUID(0x0c), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_MIC_FAULTS,
              .val_handle = &value_handles[CONNECTIVITY_BLE_MIC_FAULTS] },
            { .uuid = TOY_UUID(0x0d), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_AIRFLOW_DIAGNOSTICS,
              .val_handle = &value_handles[CONNECTIVITY_BLE_AIRFLOW_DIAGNOSTICS] },
            { .uuid = TOY_UUID(0x0e), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_GUIDE,
              .val_handle = &value_handles[CONNECTIVITY_BLE_GUIDE] },
            { .uuid = TOY_UUID(0x0f), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_EMOTION_PROFILE,
              .val_handle = &value_handles[CONNECTIVITY_BLE_EMOTION_PROFILE] },
            { .uuid = TOY_UUID(0x10), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_STATE_EXTENDED,
              .val_handle = &value_handles[CONNECTIVITY_BLE_STATE_EXTENDED] },
            { .uuid = TOY_UUID(0x11), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_FEED_STATUS,
              .val_handle = &value_handles[CONNECTIVITY_BLE_FEED_STATUS] },
            { .uuid = TOY_UUID(0x12), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
              .access_cb = query_access, .arg = &breath_archive_reply },
            { .uuid = TOY_UUID(0x13), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_AUDIO_STATUS_EXTENDED,
              .val_handle = &value_handles[CONNECTIVITY_BLE_AUDIO_STATUS_EXTENDED] },
            { .uuid = TOY_UUID(0x14), .flags = BLE_GATT_CHR_F_READ,
              .access_cb = read_audio_catalog_version },
            { .uuid = TOY_UUID(0x15), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_LED_SETTINGS,
              .val_handle = &value_handles[CONNECTIVITY_BLE_LED_SETTINGS] },
            { .uuid = TOY_UUID(0x16), .flags = BLE_GATT_CHR_F_READ, .access_cb = read_usb_identity },
            { .uuid = TOY_UUID(0x17), .flags = BLE_GATT_CHR_F_NOTIFY,
              .access_cb = live_notify_only, .val_handle = &live_handle },
            { .uuid = TOY_UUID(0x18), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_PREFERENCES,
              .val_handle = &value_handles[CONNECTIVITY_BLE_PREFERENCES] },
            { .uuid = TOY_UUID(0x19), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_PALETTE,
              .val_handle = &value_handles[CONNECTIVITY_BLE_PALETTE] },
            { .uuid = TOY_UUID(0x1a), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_GUIDE_TIMING,
              .val_handle = &value_handles[CONNECTIVITY_BLE_GUIDE_TIMING] },
#ifdef CONFIG_TOY_CANTEEN
            { .uuid = TOY_UUID(0x1b), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_LAMP,
              .val_handle = &value_handles[CONNECTIVITY_BLE_LAMP] },
#endif
            {0},
        },
    },
    {0},
};

void connectivity_ble_publish(connectivity_ble_channel_t channel, const uint8_t *packet, size_t length)
{
    if ((unsigned)channel >= CONNECTIVITY_BLE_CHANNEL_COUNT || length > CONNECTIVITY_BLE_PACKET_MAX) {
        return;
    }
    portENTER_CRITICAL(&packet_lock);
    memcpy(packets[channel].bytes, packet, length);
    packets[channel].length = length;
    portEXIT_CRITICAL(&packet_lock);
    if (enter_radio()) {
        if (value_handles[channel]) ble_gatts_chr_updated(value_handles[channel]);
        leave_radio(false);
    }
}

static void clear_control_session(void)
{
    update_live_owner(BLE_HS_CONN_HANDLE_NONE);
    atomic_store_explicit(&control_session, 0, memory_order_relaxed);
    control_connection = BLE_HS_CONN_HANDLE_NONE;
    audio_reply.session = 0;
    breath_replay_reply.session = 0;
    breath_archive_reply.session = 0;
}

static void update_stream_owner(uint16_t connection)
{
    stream_owner = connection;
    atomic_fetch_add_explicit(&stream_epoch, 1, memory_order_relaxed);
}

static void on_host_reset(int reason)
{
    (void)reason;
    ble_advertising_reset();
    clear_control_session();
    update_stream_owner(BLE_HS_CONN_HANDLE_NONE);
}

static int on_gap_event(struct ble_gap_event *event, void *arg)
{
    if (event->type == BLE_GAP_EVENT_CONNECT && event->connect.status == 0) {
        if (!enter_radio()) return 0;
        update_live_owner(BLE_HS_CONN_HANDLE_NONE);
        update_stream_owner(BLE_HS_CONN_HANDLE_NONE);
        control_connection = event->connect.conn_handle;
        if (++control_sequence == 0) {
            ++control_sequence;
        }
        atomic_store_explicit(&control_session, control_sequence, memory_order_relaxed);
        leave_radio(true);
    } else if (event->type == BLE_GAP_EVENT_DISCONNECT && event->disconnect.conn.conn_handle == control_connection) {
        clear_control_session();
    }
    if (event->type == BLE_GAP_EVENT_SUBSCRIBE && event->subscribe.attr_handle == live_handle &&
        event->subscribe.conn_handle == control_connection && event->subscribe.cur_notify != event->subscribe.prev_notify) {
        update_live_owner(event->subscribe.cur_notify ? control_connection : BLE_HS_CONN_HANDLE_NONE);
    }
    if (event->type == BLE_GAP_EVENT_SUBSCRIBE && event->subscribe.attr_handle == stream_handle) {
        const uint16_t connection = event->subscribe.conn_handle;
        if (event->subscribe.cur_notify && connection == control_connection &&
            (connection != stream_owner || !event->subscribe.prev_notify)) {
            update_stream_owner(connection);
        } else if (!event->subscribe.cur_notify && connection == stream_owner) {
            update_stream_owner(BLE_HS_CONN_HANDLE_NONE);
        }
    }
    if (event->type == BLE_GAP_EVENT_DISCONNECT && event->disconnect.conn.conn_handle == stream_owner) {
        update_stream_owner(BLE_HS_CONN_HANDLE_NONE);
    }
    if (!atomic_load(&stopping) && atomic_load_explicit(&startup_outcome, memory_order_relaxed) != BLE_START_FAILED) {
        ble_advertising_on_event(event);
    }
    return 0;
}

static void finish_ble_startup(int result)
{
    unsigned expected = BLE_START_PENDING;
    const unsigned outcome = result == 0 ? BLE_START_READY : BLE_START_FAILED;
    if (atomic_compare_exchange_strong_explicit(&startup_outcome, &expected, outcome,
                                                memory_order_relaxed, memory_order_relaxed)) {
        if (outcome == BLE_START_READY) open_radio();
        xEventGroupSetBits(startup, outcome);
    } else if (expected == BLE_START_FAILED && result == 0) {
        // The main task timed out during the final attempt. Do not advertise in USB recovery mode.
        ble_advertising_reset();
        ble_gap_adv_stop();
    }
}

static void on_host_sync(void)
{
    if (atomic_load(&stopping)) return;
    const unsigned outcome = atomic_load_explicit(&startup_outcome, memory_order_relaxed);
    if (outcome == BLE_START_FAILED) {
        return;
    }
    uint8_t own_addr_type;
    int rc = ble_hs_util_ensure_addr(0);
    if (rc == 0) {
        rc = ble_hs_id_infer_auto(0, &own_addr_type);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE address initialization failed: %d", rc);
        finish_ble_startup(rc);
    } else {
        ble_advertising_sync(own_addr_type, outcome == BLE_START_PENDING ? finish_ble_startup : NULL);
    }
}

static void host_task(void *arg)
{
    // Keep a single host task and stack across wake cycles. The parked task does
    // not touch the host queue or the controller until the new port is ready.
    for (;;) {
        nimble_port_run();
        xEventGroupSetBits(startup, BLE_HOST_PARKED);
        xEventGroupWaitBits(startup, BLE_HOST_RUN, pdTRUE, pdFALSE, portMAX_DELAY);
    }
}

static esp_err_t unload_port(void)
{
    // IDF deinitializes the NimBLE host, controller and NPL pools together. A
    // partial deinit must never be followed by another init on the same objects.
    port_error = nimble_port_deinit();
    port_loaded = false;
    return port_error;
}

static esp_err_t stop_port(void)
{
    if (!atomic_load(&stopping)) {
        atomic_store(&stopping, true);
        ble_advertising_pause(true);
        // This call waits for the host to terminate existing connections.
        if (nimble_port_stop() != 0) {
            atomic_store(&stopping, false);
            if (atomic_load(&startup_outcome) == BLE_START_READY) {
                open_radio();
                ble_advertising_pause(false);
            }
            return ESP_FAIL;
        }
    }
    const EventBits_t bits = xEventGroupWaitBits(startup, BLE_HOST_PARKED, pdFALSE, pdFALSE,
                                               pdMS_TO_TICKS(2000));
    if (!(bits & BLE_HOST_PARKED)) return ESP_ERR_TIMEOUT;
    clear_control_session();
    update_stream_owner(BLE_HS_CONN_HANDLE_NONE);
    memset(value_handles, 0, sizeof(value_handles));
    stream_handle = live_handle = 0;
    ble_advertising_deinit();
    ble_npl_event_deinit(&stream_notify_event);
    // Reserve INVALID_STATE for a busy application, where the caller keeps running.
    return unload_port() == ESP_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t connectivity_ble_suspend(uint32_t idle_ms)
{
    if (!port_loaded || atomic_load(&stopping)) return ESP_ERR_INVALID_STATE;
    // The worker owns stack-backed event data until its host callback has replied.
    // Refuse entry during a pending transfer, even if the caller uses a short timeout.
    if (uxQueueMessagesWaiting(stream_requests)) return ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&live_lock);
    const bool pending = live.head != live.tail;
    portEXIT_CRITICAL(&live_lock);
    portENTER_CRITICAL(&lifecycle_lock);
    const bool idle = !pending && !closing && !users &&
                      esp_timer_get_time() - last_activity_us >= (int64_t)idle_ms * 1000;
    if (idle) closing = true;
    portEXIT_CRITICAL(&lifecycle_lock);
    return idle ? stop_port() : ESP_ERR_INVALID_STATE;
}

esp_err_t connectivity_ble_resume(void)
{
    if (!saved_name[0]) return ESP_ERR_INVALID_STATE;
    if (port_error != ESP_OK) return port_error;
    if (port_loaded) {
        if (!atomic_load(&stopping) && atomic_load(&startup_outcome) == BLE_START_READY) return ESP_OK;
        const esp_err_t cleanup = stop_port();
        if (cleanup != ESP_OK) return cleanup;
    }
    const esp_err_t result = nimble_port_init();
    if (result != ESP_OK) {
        return result;
    }
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_svc_gap_device_name_set(saved_name) != 0 ||
        ble_gatts_count_cfg(services) != 0 || ble_gatts_add_svcs(services) != 0 ||
        canteen_ble_register(canteen_write_guard) != 0) {
        unload_port();
        return ESP_FAIL;
    }
    if (!stream_requests) {
        stream_requests = xQueueCreate(1, sizeof(stream_request_t));
        TaskHandle_t stream_task_handle;
        if (!stream_requests || xTaskCreate(stream_task, "ble_audio", 4096, NULL, 4, &stream_task_handle) != pdPASS) {
            if (stream_requests) vQueueDelete(stream_requests);
            stream_requests = NULL;
            unload_port();
            return ESP_ERR_NO_MEM;
        }
    }
    if (ble_advertising_init(canteen_ble_uuid(), BLE_UUID128(services[0].uuid), on_gap_event) != 0) {
        unload_port();
        return ESP_ERR_NO_MEM;
    }
    ble_npl_event_init(&stream_notify_event, notify_stream_on_host, NULL);
    ble_store_config_init();
    ble_hs_cfg.reset_cb = on_host_reset;
    ble_hs_cfg.sync_cb = on_host_sync;
    if (!startup) startup = xEventGroupCreateStatic(&startup_events);
    xEventGroupClearBits(startup, BLE_START_READY | BLE_START_FAILED | BLE_HOST_PARKED);
    port_loaded = true;
    atomic_store(&stopping, false);
    atomic_store_explicit(&startup_outcome, BLE_START_PENDING, memory_order_relaxed);
    if (!host_created) {
        host_created = true;
        nimble_port_freertos_init(host_task);
    } else {
        xEventGroupSetBits(startup, BLE_HOST_RUN);
    }

    const EventBits_t state = xEventGroupWaitBits(startup, BLE_START_READY | BLE_START_FAILED,
                                                 pdFALSE, pdFALSE, pdMS_TO_TICKS(5000));
    if (state & BLE_START_READY) {
        return ESP_OK;
    }
    unsigned expected = BLE_START_PENDING;
    if (atomic_compare_exchange_strong_explicit(&startup_outcome, &expected, BLE_START_FAILED,
                                                memory_order_relaxed, memory_order_relaxed)) {
        ble_advertising_pause(true);
        return ESP_ERR_TIMEOUT;
    }
    if (expected != BLE_START_READY) ble_advertising_pause(true);
    return expected == BLE_START_READY ? ESP_OK : ESP_FAIL;
}

esp_err_t connectivity_ble_start(const char *device_name, connectivity_ble_control_t command,
                                 connectivity_ble_transfer_t transfer, connectivity_ble_transfer_t breath_replay,
                                 connectivity_ble_transfer_t breath_archive,
                                 connectivity_ble_control_t canteen_command)
{
    if (!device_name || !command || !transfer || !breath_replay || !breath_archive || !canteen_command ||
        device_name[0] == '\0' || strlen(device_name) > BLE_NAME_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (saved_name[0]) return ESP_ERR_INVALID_STATE;
    strcpy(saved_name, device_name);
    receive_command = command;
    receive_canteen = canteen_command;
    audio_reply.query = transfer;
    breath_replay_reply.query = breath_replay;
    breath_archive_reply.query = breath_archive;
    return connectivity_ble_resume();
}
