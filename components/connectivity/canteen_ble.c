#include "canteen_ble.h"

#include "host/ble_att.h"
#include "host/ble_hs.h"

static const ble_uuid128_t service_uuid = BLE_UUID128_INIT(
    0xca, 0x7b, 0xf1, 0xdb, 0x1e, 0xf5, 0x8d, 0x97, 0x8b, 0x44, 0x17, 0xec, 0x54, 0x7d, 0x66, 0x40);
static const ble_uuid128_t notify_uuid = BLE_UUID128_INIT(
    0xcf, 0x9e, 0x8a, 0x89, 0x2d, 0x26, 0x14, 0x93, 0x0e, 0x41, 0xbd, 0x76, 0x65, 0xed, 0x95, 0xcd);
static const ble_uuid128_t write_uuid = BLE_UUID128_INIT(
    0xef, 0x4c, 0xdc, 0x57, 0xe9, 0x64, 0xd9, 0x8f, 0xe9, 0x4c, 0x53, 0xe6, 0x99, 0x32, 0x08, 0xce);

static connectivity_ble_control_t receive_canteen_command;

static int legacy_notify_value(uint16_t connection, uint16_t attribute, struct ble_gatt_access_ctxt *context, void *arg)
{
    // NimBLE requires a callback for the notify characteristic older clients subscribe to.
    return 0;
}

static int write_value(uint16_t connection, uint16_t attribute, struct ble_gatt_access_ctxt *context, void *arg)
{
    const uint32_t session = connectivity_ble_session_for_connection(connection);
    if (session == 0) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    uint8_t packet[CONNECTIVITY_BLE_PACKET_MAX];
    uint16_t count;
    if (ble_hs_mbuf_to_flat(context->om, packet, sizeof(packet), &count) != 0) {
        return 0;  // Unknown messages are ignored by the text protocol.
    }
    const esp_err_t result = receive_canteen_command(packet, count, session);
    if (result == ESP_OK) {
        return 0;
    }
    return result == ESP_ERR_NO_MEM ? BLE_ATT_ERR_INSUFFICIENT_RES : BLE_ATT_ERR_VALUE_NOT_ALLOWED;
}

static const struct ble_gatt_svc_def services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &service_uuid.u,
        .characteristics = (const struct ble_gatt_chr_def[]) {
            { .uuid = &notify_uuid.u, .flags = BLE_GATT_CHR_F_NOTIFY,
              .access_cb = legacy_notify_value },
            { .uuid = &write_uuid.u, .flags = BLE_GATT_CHR_F_WRITE, .access_cb = write_value },
            {0},
        },
    },
    {0},
};

const ble_uuid128_t *canteen_ble_uuid(void)
{
    return &service_uuid;
}

int canteen_ble_register(connectivity_ble_control_t command)
{
    receive_canteen_command = command;
    const int result = ble_gatts_count_cfg(services);
    return result == 0 ? ble_gatts_add_svcs(services) : result;
}
