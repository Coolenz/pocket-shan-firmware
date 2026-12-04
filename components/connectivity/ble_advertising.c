#include "ble_advertising.h"

#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "sdkconfig.h"
#include "services/gap/ble_svc_gap.h"

#ifdef CONFIG_TOY_BLE_ADAPTIVE_ADVERTISING
#define FAST_DURATION_MS (CONFIG_TOY_BLE_ADV_FAST_SECONDS * 1000)
#define IDLE_INTERVAL_MS CONFIG_TOY_BLE_ADV_IDLE_INTERVAL_MS
#else
#define FAST_DURATION_MS BLE_HS_FOREVER
#define IDLE_INTERVAL_MS CONFIG_TOY_BLE_ADV_INTERVAL_MS
#endif

static const char *TAG = "ble_advertising";
static const ble_uuid128_t *canteen_service;
static const ble_uuid128_t *toy_service;
static ble_gap_event_fn *gap_callback;
static struct ble_npl_callout restart_callout;
static struct ble_npl_event restart_event;
static uint8_t own_addr_type;

enum { RETRY_MS = 250, MAX_RUNTIME_RETRY_MS = 4000, STARTUP_RETRIES = 15 };

// Below, all mutable state is owned by NimBLE's host event queue.
static uint16_t connection_handle = BLE_HS_CONN_HANDLE_NONE;
static bool idle_advertising;
static bool restart_pending;
static ble_npl_time_t restart_due;
static ble_advertising_start_fn *startup_callback;
static unsigned startup_retries;
static unsigned runtime_retry_ms = RETRY_MS;

static int start_advertising(void)
{
    const uint16_t interval_ms = idle_advertising ? IDLE_INTERVAL_MS : CONFIG_TOY_BLE_ADV_INTERVAL_MS;
    const uint16_t interval = BLE_GAP_ADV_ITVL_MS(interval_ms);
    const int32_t duration_ms = idle_advertising ? BLE_HS_FOREVER : FAST_DURATION_MS;
    const char *name = ble_svc_gap_device_name();
    const struct ble_hs_adv_fields fields = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
        .uuids128 = canteen_service,
        .num_uuids128 = 1,
        .uuids128_is_complete = 0,
        .name = (const uint8_t *)name,
        .name_len = strlen(name),
        .name_is_complete = 1,
    };
    const struct ble_hs_adv_fields scan_response = {
        .uuids128 = toy_service,
        .num_uuids128 = 1,
        .uuids128_is_complete = 1,
    };
    const struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = interval,
        .itvl_max = interval,
    };

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc == 0) {
        rc = ble_gap_adv_rsp_set_fields(&scan_response);
    }
    if (rc == 0) {
        rc = ble_gap_adv_start(own_addr_type, NULL, duration_ms, &params, gap_callback, NULL);
    }
    if (rc == 0) {
        const char *phase = idle_advertising ? "idle" : (duration_ms == BLE_HS_FOREVER ? "fixed" : "fast");
        ESP_LOGI(TAG, "Advertising as %s every %u ms (%s)", name, (unsigned)interval_ms, phase);
    } else {
        ESP_LOGW(TAG, "Could not start advertising: %d", rc);
    }
    return rc;
}

static bool schedule_restart(ble_npl_time_t delay)
{
    restart_due = ble_npl_time_get() + delay;
    const ble_npl_error_t rc = ble_npl_callout_reset(&restart_callout, delay);
    restart_pending = rc == BLE_NPL_OK;
    if (!restart_pending) {
        ESP_LOGE(TAG, "Could not schedule advertising restart: %d", rc);
    }
    return restart_pending;
}

static void cancel_restart(void)
{
    // The timer may already have posted work to the host queue.
    restart_pending = false;
    ble_npl_callout_stop(&restart_callout);
}

static void finish_startup(int result)
{
    ble_advertising_start_fn *complete = startup_callback;
    startup_callback = NULL;
    if (complete) {
        complete(result);
    }
}

static void try_advertising(void)
{
    const int rc = start_advertising();
    if (rc == 0) {
        runtime_retry_ms = RETRY_MS;
        finish_startup(0);
        return;
    }
    if (!startup_callback) {
        // Controller errors can be temporary even after the first successful connection.
        if (rc != BLE_HS_EINVAL && schedule_restart(ble_npl_time_ms_to_ticks32(runtime_retry_ms)) &&
            runtime_retry_ms < MAX_RUNTIME_RETRY_MS) {
            runtime_retry_ms *= 2;
        }
        return;
    }
    const bool retryable = rc == BLE_HS_EAGAIN || rc == BLE_HS_EALREADY || rc == BLE_HS_EBUSY ||
                           rc == BLE_HS_ENOMEM || rc == BLE_HS_EPREEMPTED;
    if (retryable && startup_retries > 0) {
        --startup_retries;
        if (schedule_restart(ble_npl_time_ms_to_ticks32(RETRY_MS))) {
            return;
        }
    }
    finish_startup(rc);
}

static void restart_advertising(struct ble_npl_event *event)
{
    (void)event;
    if (!restart_pending || (int32_t)(ble_npl_time_get() - restart_due) < 0) {
        return;
    }
    restart_pending = false;
    if (!ble_hs_synced()) {
        return;
    }
    if (connection_handle != BLE_HS_CONN_HANDLE_NONE || ble_gap_adv_active()) {
        runtime_retry_ms = RETRY_MS;
        finish_startup(0);
        return;
    }
    try_advertising();
}

static void post_restart(struct ble_npl_event *event)
{
    (void)event;
    // Neither NPL timer backend may manipulate the host-owned advertising state directly.
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &restart_event);
}

int ble_advertising_init(const ble_uuid128_t *canteen_uuid, const ble_uuid128_t *toy_uuid,
                         ble_gap_event_fn *on_gap_event)
{
    canteen_service = canteen_uuid;
    toy_service = toy_uuid;
    gap_callback = on_gap_event;
    const int rc = ble_npl_callout_init(&restart_callout, NULL, post_restart, NULL);
    if (rc == 0) {
        ble_npl_event_init(&restart_event, restart_advertising, NULL);
    }
    return rc;
}

void ble_advertising_reset(void)
{
    cancel_restart();
    connection_handle = BLE_HS_CONN_HANDLE_NONE;
    idle_advertising = false;
    runtime_retry_ms = RETRY_MS;
    startup_callback = NULL;
}

void ble_advertising_sync(uint8_t address_type, ble_advertising_start_fn *on_start)
{
    ble_advertising_reset();
    own_addr_type = address_type;
    startup_callback = on_start;
    startup_retries = STARTUP_RETRIES;
    try_advertising();
}

void ble_advertising_on_event(const struct ble_gap_event *event)
{
    if (!ble_hs_synced()) {
        return;
    }
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            connection_handle = event->connect.conn_handle;
            cancel_restart();
            runtime_retry_ms = RETRY_MS;
            finish_startup(0);
        } else if (connection_handle == BLE_HS_CONN_HANDLE_NONE) {
            schedule_restart(1);
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        // The link can fail before NimBLE reports a successful connection.
        if ((connection_handle != BLE_HS_CONN_HANDLE_NONE && event->disconnect.conn.conn_handle == connection_handle) ||
            (connection_handle == BLE_HS_CONN_HANDLE_NONE && !ble_gap_adv_active())) {
            if (connection_handle != BLE_HS_CONN_HANDLE_NONE) {
                idle_advertising = FAST_DURATION_MS != BLE_HS_FOREVER;
            }
            connection_handle = BLE_HS_CONN_HANDLE_NONE;
            schedule_restart(1);
        }
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (connection_handle == BLE_HS_CONN_HANDLE_NONE && event->adv_complete.reason != 0) {
            if (FAST_DURATION_MS != BLE_HS_FOREVER && event->adv_complete.reason == BLE_HS_ETIMEOUT) {
                idle_advertising = true;
            }
            schedule_restart(1);
        }
        break;
    }
}
