#include "connectivity_ble.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "host/ble_att.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

enum {
    BLE_NAME_MAX_LEN = 26,  // 31-byte legacy advertisement minus flags and name headers
    BLE_START_READY = BIT0,
    BLE_START_FAILED = BIT1,
};

static const char *TAG = "connectivity_ble";
static StaticEventGroup_t startup_events;
static EventGroupHandle_t startup;
static uint8_t own_addr_type;
static connectivity_ble_command_t receive_command;
static portMUX_TYPE packet_lock = portMUX_INITIALIZER_UNLOCKED;
static uint16_t value_handles[CONNECTIVITY_BLE_CHANNEL_COUNT];
static struct {
    uint8_t bytes[CONNECTIVITY_BLE_PACKET_MAX];
    size_t length;
} packets[CONNECTIVITY_BLE_CHANNEL_COUNT];

static int on_gap_event(struct ble_gap_event *event, void *arg);
void ble_store_config_init(void);

// a0f11ea0-4c10-47b9-93b3-5f44ad010000, then 0001 through 0004.
#define TOY_UUID(number) BLE_UUID128_DECLARE(number, 0x00, 0x01, 0xad, 0x44, 0x5f, 0xb3, 0x93, \
                                            0xb9, 0x47, 0x10, 0x4c, 0xa0, 0x1e, 0xf1, 0xa0)

static int write_command(uint16_t connection, uint16_t attribute, struct ble_gatt_access_ctxt *context, void *arg)
{
    uint8_t bytes[CONNECTIVITY_BLE_PACKET_MAX];
    uint16_t length;
    if (ble_hs_mbuf_to_flat(context->om, bytes, sizeof(bytes), &length) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    const esp_err_t result = receive_command(bytes, length);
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

static int start_advertising(void)
{
    const char *name = ble_svc_gap_device_name();
    const struct ble_hs_adv_fields fields = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
        .name = (const uint8_t *)name,
        .name_len = strlen(name),
        .name_is_complete = 1,
    };
    const struct ble_hs_adv_fields scan_response = {
        .uuids128 = BLE_UUID128(services[0].uuid),
        .num_uuids128 = 1,
        .uuids128_is_complete = 1,
    };
    const struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = 160,  // 100 ms in 0.625 ms advertising units
        .itvl_max = 160,
    };

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc == 0) {
        rc = ble_gap_adv_rsp_set_fields(&scan_response);
    }
    if (rc == 0) {
        rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &params, on_gap_event, NULL);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "Advertising failed: %d", rc);
    }
    return rc;
}

static int on_gap_event(struct ble_gap_event *event, void *arg)
{
    if (event->type == BLE_GAP_EVENT_DISCONNECT || event->type == BLE_GAP_EVENT_ADV_COMPLETE ||
        (event->type == BLE_GAP_EVENT_CONNECT && event->connect.status != 0)) {
        start_advertising();
    }
    return 0;
}

static void on_host_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc == 0) {
        rc = ble_hs_id_infer_auto(0, &own_addr_type);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE address initialization failed: %d", rc);
    } else {
        rc = start_advertising();
    }
    xEventGroupSetBits(startup, rc == 0 ? BLE_START_READY : BLE_START_FAILED);
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t connectivity_ble_start(const char *device_name, connectivity_ble_command_t command)
{
    if (!device_name || !command || device_name[0] == '\0' || strlen(device_name) > BLE_NAME_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    const esp_err_t result = nimble_port_init();
    if (result != ESP_OK) {
        return result;
    }
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_svc_gap_device_name_set(device_name) != 0 ||
        ble_gatts_count_cfg(services) != 0 || ble_gatts_add_svcs(services) != 0) {
        nimble_port_deinit();
        return ESP_FAIL;
    }
    receive_command = command;
    ble_store_config_init();
    ble_hs_cfg.sync_cb = on_host_sync;
    startup = xEventGroupCreateStatic(&startup_events);
    nimble_port_freertos_init(host_task);

    const EventBits_t state = xEventGroupWaitBits(startup, BLE_START_READY | BLE_START_FAILED,
                                                 pdFALSE, pdFALSE, pdMS_TO_TICKS(5000));
    if (state & BLE_START_READY) {
        ESP_LOGI(TAG, "Advertising as %s", device_name);
        return ESP_OK;
    }
    return (state & BLE_START_FAILED) ? ESP_FAIL : ESP_ERR_TIMEOUT;
}
