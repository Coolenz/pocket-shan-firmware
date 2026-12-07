#include "connectivity_ble.h"
#include "ble_advertising.h"
#include "canteen_ble.h"

#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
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
    STREAM_WINDOW_SIZE = 4096,
    STREAM_HEADER_SIZE = 4,
    STREAM_READ_SIZE = 9,
    STREAM_REQUEST_SIZE = 11,
    BREATH_REPLAY_MAX_BYTES = 128,
    BREATH_ARCHIVE_MAX_BYTES = 190,
};

typedef struct {
    uint8_t *data;
    size_t capacity, size;
    uint32_t session;
    connectivity_ble_transfer_t query;
} history_reply_t;

static const char *TAG = "connectivity_ble";
static StaticEventGroup_t startup_events;
static EventGroupHandle_t startup;
static atomic_uint startup_outcome;
static connectivity_ble_control_t receive_command;
static connectivity_ble_transfer_t receive_transfer;
static uint16_t control_connection = BLE_HS_CONN_HANDLE_NONE;
static uint32_t control_sequence;
static atomic_uint control_session;
static uint16_t transfer_owner = BLE_HS_CONN_HANDLE_NONE;
static uint8_t transfer_data[CONNECTIVITY_BLE_TRANSFER_MAX];
static size_t transfer_size;
static uint8_t breath_replay_data[BREATH_REPLAY_MAX_BYTES];
static uint8_t breath_archive_data[BREATH_ARCHIVE_MAX_BYTES];
static history_reply_t breath_replay_reply = { .data = breath_replay_data, .capacity = sizeof(breath_replay_data) };
static history_reply_t breath_archive_reply = { .data = breath_archive_data, .capacity = sizeof(breath_archive_data) };
static uint16_t stream_handle, stream_owner = BLE_HS_CONN_HANDLE_NONE;
static atomic_uint stream_epoch;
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
} stream_request_t;

// One send at a time. The worker retains the request and bytes until the host task replies.
static struct {
    const stream_request_t *request;
    const uint8_t *packet;
    size_t size;
    TaskHandle_t waiter;
    int result;
} stream_notification;

// a0f11ea0-4c10-47b9-93b3-5f44ad010000, then 0001 through 0014.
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
    const esp_err_t result = receive_command(bytes, length, session);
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

static int audio_transfer(uint16_t connection, uint16_t attribute, struct ble_gatt_access_ctxt *context, void *arg)
{
    if (context->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (connection != transfer_owner) {
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        }
        return os_mbuf_append(context->om, transfer_data, transfer_size) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    uint8_t command[CONNECTIVITY_BLE_PACKET_MAX];
    uint16_t length;
    transfer_owner = BLE_HS_CONN_HANDLE_NONE;
    if (ble_hs_mbuf_to_flat(context->om, command, sizeof(command), &length) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (receive_transfer(command, length, transfer_data, sizeof(transfer_data), &transfer_size) != ESP_OK) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    transfer_owner = connection;
    return 0;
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

static int history_query_access(uint16_t connection, uint16_t attribute, struct ble_gatt_access_ctxt *context, void *arg)
{
    history_reply_t *reply = arg;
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
    stream_request_t request = {
        .connection = connection, .token = command[9] | (uint16_t)command[10] << 8,
        .epoch = atomic_fetch_add_explicit(&stream_epoch, 1, memory_order_relaxed) + 1,
    };
    memcpy(request.packet, command, sizeof(request.packet));
    // A retry supersedes any pending window. Overwrite always succeeds on this single-entry queue.
    xQueueOverwrite(stream_requests, &request);
    return 0;
}

static bool stream_request_current(const stream_request_t *request)
{
    return atomic_load_explicit(&stream_epoch, memory_order_relaxed) == request->epoch;
}

static void notify_stream_on_host(struct ble_npl_event *event)
{
    (void)event;
    const stream_request_t *request = stream_notification.request;
    int result = BLE_HS_ENOTCONN;
    // GAP events and transport decisions both run on the host task. A reused handle cannot revive an old send.
    if (stream_request_current(request) && stream_owner == request->connection && control_connection == request->connection) {
        struct os_mbuf *mbuf = ble_hs_mbuf_from_flat(stream_notification.packet, stream_notification.size);
        result = mbuf ? ble_gatts_notify_custom(request->connection, stream_handle, mbuf) : BLE_HS_ENOMEM;
    }
    stream_notification.result = result;
    xTaskNotifyGive(stream_notification.waiter);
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
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        if (!stream_request_current(request)) {
            return false;
        }
        stream_notification.request = request;
        stream_notification.packet = packet;
        stream_notification.size = STREAM_HEADER_SIZE + count;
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

static void stream_task(void *arg)
{
    stream_request_t request;
    for (;;) {
        xQueueReceive(stream_requests, &request, portMAX_DELAY);
        if (!stream_request_current(&request)) {
            continue;
        }
        const uint16_t mtu = ble_att_mtu(request.connection);
        if (mtu <= 3 + STREAM_HEADER_SIZE || !stream_request_current(&request)) {
            continue;
        }
        const uint16_t room = mtu - 3 - STREAM_HEADER_SIZE;
        size_t count;
        const esp_err_t error = receive_transfer(request.packet, sizeof(request.packet), stream_buffer,
                                                  sizeof(stream_buffer), &count);
        if (error != ESP_OK || count == 0 || count > sizeof(stream_buffer)) {
            send_stream(&request, UINT16_MAX, NULL, 0);
            continue;
        }
        for (size_t offset = 0; offset < count;) {
            const size_t n = count - offset < room ? count - offset : room;
            if (!send_stream(&request, offset, stream_buffer + offset, n)) {
                break;
            }
            offset += n;
        }
    }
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
              .access_cb = audio_transfer },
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
              .access_cb = history_query_access, .arg = &breath_replay_reply },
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
              .access_cb = history_query_access, .arg = &breath_archive_reply },
            { .uuid = TOY_UUID(0x13), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_AUDIO_STATUS_EXTENDED,
              .val_handle = &value_handles[CONNECTIVITY_BLE_AUDIO_STATUS_EXTENDED] },
            { .uuid = TOY_UUID(0x14), .flags = BLE_GATT_CHR_F_READ,
              .access_cb = read_audio_catalog_version },
            { .uuid = TOY_UUID(0x15), .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = read_packet, .arg = (void *)(uintptr_t)CONNECTIVITY_BLE_LED_SETTINGS,
              .val_handle = &value_handles[CONNECTIVITY_BLE_LED_SETTINGS] },
            { .uuid = TOY_UUID(0x16), .flags = BLE_GATT_CHR_F_READ, .access_cb = read_usb_identity },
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
    if (value_handles[channel]) {
        ble_gatts_chr_updated(value_handles[channel]);
    }
}

static void clear_control_session(void)
{
    atomic_store_explicit(&control_session, 0, memory_order_relaxed);
    control_connection = BLE_HS_CONN_HANDLE_NONE;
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
    transfer_owner = BLE_HS_CONN_HANDLE_NONE;
}

static int on_gap_event(struct ble_gap_event *event, void *arg)
{
    if (event->type == BLE_GAP_EVENT_CONNECT && event->connect.status == 0) {
        update_stream_owner(BLE_HS_CONN_HANDLE_NONE);
        control_connection = event->connect.conn_handle;
        if (++control_sequence == 0) {
            ++control_sequence;
        }
        atomic_store_explicit(&control_session, control_sequence, memory_order_relaxed);
    } else if (event->type == BLE_GAP_EVENT_DISCONNECT && event->disconnect.conn.conn_handle == control_connection) {
        clear_control_session();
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
    if (event->type == BLE_GAP_EVENT_DISCONNECT && event->disconnect.conn.conn_handle == transfer_owner) {
        transfer_owner = BLE_HS_CONN_HANDLE_NONE;
    }
    if (atomic_load_explicit(&startup_outcome, memory_order_relaxed) != BLE_START_FAILED) {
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
        xEventGroupSetBits(startup, outcome);
    } else if (expected == BLE_START_FAILED && result == 0) {
        // The main task timed out during the final attempt. Do not advertise in USB recovery mode.
        ble_advertising_reset();
        ble_gap_adv_stop();
    }
}

static void on_host_sync(void)
{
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
    nimble_port_run();
    nimble_port_freertos_deinit();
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

    const esp_err_t result = nimble_port_init();
    if (result != ESP_OK) {
        return result;
    }
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_svc_gap_device_name_set(device_name) != 0 ||
        ble_gatts_count_cfg(services) != 0 || ble_gatts_add_svcs(services) != 0 ||
        canteen_ble_register(canteen_command) != 0) {
        nimble_port_deinit();
        return ESP_FAIL;
    }
    receive_command = command;
    receive_transfer = transfer;
    breath_replay_reply.query = breath_replay;
    breath_archive_reply.query = breath_archive;
    stream_requests = xQueueCreate(1, sizeof(stream_request_t));
    TaskHandle_t stream_task_handle;
    if (!stream_requests || xTaskCreate(stream_task, "ble_audio", 4096, NULL, 4, &stream_task_handle) != pdPASS) {
        if (stream_requests) {
            vQueueDelete(stream_requests);
        }
        nimble_port_deinit();
        return ESP_ERR_NO_MEM;
    }
    if (ble_advertising_init(canteen_ble_uuid(), BLE_UUID128(services[0].uuid), on_gap_event) != 0) {
        vTaskDelete(stream_task_handle);
        vQueueDelete(stream_requests);
        nimble_port_deinit();
        return ESP_ERR_NO_MEM;
    }
    ble_npl_event_init(&stream_notify_event, notify_stream_on_host, NULL);
    ble_store_config_init();
    ble_hs_cfg.reset_cb = on_host_reset;
    ble_hs_cfg.sync_cb = on_host_sync;
    startup = xEventGroupCreateStatic(&startup_events);
    atomic_store_explicit(&startup_outcome, BLE_START_PENDING, memory_order_relaxed);
    nimble_port_freertos_init(host_task);

    const EventBits_t state = xEventGroupWaitBits(startup, BLE_START_READY | BLE_START_FAILED,
                                                 pdFALSE, pdFALSE, pdMS_TO_TICKS(5000));
    if (state & BLE_START_READY) {
        return ESP_OK;
    }
    unsigned expected = BLE_START_PENDING;
    if (atomic_compare_exchange_strong_explicit(&startup_outcome, &expected, BLE_START_FAILED,
                                                memory_order_relaxed, memory_order_relaxed)) {
        return ESP_ERR_TIMEOUT;
    }
    return expected == BLE_START_READY ? ESP_OK : ESP_FAIL;
}
