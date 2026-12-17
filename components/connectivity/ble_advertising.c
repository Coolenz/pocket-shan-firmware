#include "ble_advertising.h"
#include "connectivity_ble.h"

#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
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
static struct ble_npl_event discovery_event;
static uint8_t own_addr_type;
static atomic_bool paused = true;

// Keep the USB query independent of host event delivery and HCI command latency.
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
static connectivity_ble_status_t status;
static bool address_known;

bool connectivity_ble_get_status(connectivity_ble_status_t *out)
{
    if (!out) {
        return false;
    }
    portENTER_CRITICAL(&status_lock);
    *out = status;
    const bool available = address_known;
    portEXIT_CRITICAL(&status_lock);
    return available;
}

enum { RETRY_MS = 250, MAX_RUNTIME_RETRY_MS = 4000, STARTUP_RETRIES = 15 };

// Below, all mutable state is owned by NimBLE's host event queue.
static uint16_t connection_handle = BLE_HS_CONN_HANDLE_NONE;
static bool idle_advertising;
static bool restart_pending;
static ble_npl_time_t restart_due;
static ble_advertising_start_fn *startup_callback;
static unsigned startup_retries;
static unsigned runtime_retry_ms = RETRY_MS;

static void report_state(int result, uint16_t started_interval_ms)
{
    const bool synced = ble_hs_synced();
    const bool active = synced && ble_gap_adv_active();
    portENTER_CRITICAL(&status_lock);
    status.synced = synced;
    status.connected = synced && connection_handle != BLE_HS_CONN_HANDLE_NONE;
    status.advertising = active;
    status.last_error = result;
    if (started_interval_ms) {
        ++status.starts;
        status.interval_ms = started_interval_ms;
    }
    if (!active) {
        status.interval_ms = 0;
    }
    portEXIT_CRITICAL(&status_lock);
}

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
    report_state(rc, rc == 0 ? interval_ms : 0);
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
    if (atomic_load(&paused)) return false;
    restart_due = ble_npl_time_get() + delay;
    const ble_npl_error_t rc = ble_npl_callout_reset(&restart_callout, delay);
    restart_pending = rc == BLE_NPL_OK;
    if (!restart_pending) {
        report_state(rc, 0);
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
    if (atomic_load(&paused) || !restart_pending || (int32_t)(ble_npl_time_get() - restart_due) < 0) {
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
    if (atomic_load(&paused)) return;
    // Neither NPL timer backend may manipulate the host-owned advertising state directly.
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &restart_event);
}

static void request_discovery(struct ble_npl_event *event)
{
    (void)event;
    if (atomic_load(&paused) || !ble_hs_synced() || connection_handle != BLE_HS_CONN_HANDLE_NONE) return;
    if (ble_gap_adv_active()) {
        if (!idle_advertising || FAST_DURATION_MS == BLE_HS_FOREVER) return;
        const int rc = ble_gap_adv_stop();
        if (rc) {
            report_state(rc, 0);
            if (!ble_gap_adv_active()) schedule_restart(1);
            return;
        }
        report_state(0, 0);
    }
    idle_advertising = false;
    // Defer the restart until the host has processed any concurrent connection.
    schedule_restart(1);
}

void connectivity_ble_request_discovery(void)
{
    if (!atomic_load(&paused)) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &discovery_event);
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
        ble_npl_event_init(&discovery_event, request_discovery, NULL);
        atomic_store(&paused, false);
    }
    return rc;
}

void ble_advertising_pause(bool pause)
{
    atomic_store(&paused, pause);
    if (pause) ble_npl_callout_stop(&restart_callout);
    else connectivity_ble_request_discovery();
}

// Called only once the host has exited nimble_port_run, before the NPL pools disappear.
void ble_advertising_deinit(void)
{
    ble_advertising_reset();
    // A callback already posted before pause can be behind the host stop event.
    struct ble_npl_eventq *queue = nimble_port_get_dflt_eventq();
    ble_npl_eventq_remove(queue, &restart_event);
    ble_npl_eventq_remove(queue, &discovery_event);
    ble_npl_callout_deinit(&restart_callout);
    ble_npl_event_deinit(&restart_event);
    ble_npl_event_deinit(&discovery_event);
}

void ble_advertising_reset(void)
{
    cancel_restart();
    connection_handle = BLE_HS_CONN_HANDLE_NONE;
    idle_advertising = false;
    runtime_retry_ms = RETRY_MS;
    startup_callback = NULL;
    portENTER_CRITICAL(&status_lock);
    status.synced = status.connected = status.advertising = false;
    status.interval_ms = 0;
    portEXIT_CRITICAL(&status_lock);
}

void ble_advertising_sync(uint8_t address_type, ble_advertising_start_fn *on_start)
{
    ble_advertising_reset();
    own_addr_type = address_type;
    uint8_t addr[6];
    const int rc = ble_hs_id_copy_addr(address_type, addr, NULL);
    portENTER_CRITICAL(&status_lock);
    address_known = rc == 0;
    if (address_known) {
        for (unsigned i = 0; i < sizeof(addr); ++i) {
            status.address[i] = addr[sizeof(addr) - 1 - i];
        }
    }
    portEXIT_CRITICAL(&status_lock);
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
            report_state(0, 0);
            finish_startup(0);
        } else if (connection_handle == BLE_HS_CONN_HANDLE_NONE) {
            report_state(event->connect.status, 0);
            schedule_restart(1);
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        // The link can fail before NimBLE reports a successful connection.
        if ((connection_handle != BLE_HS_CONN_HANDLE_NONE && event->disconnect.conn.conn_handle == connection_handle) ||
            (connection_handle == BLE_HS_CONN_HANDLE_NONE && !ble_gap_adv_active())) {
            if (connection_handle != BLE_HS_CONN_HANDLE_NONE) {
#ifdef CONFIG_TOY_BLE_FAST_RECONNECT
                idle_advertising = false;
#else
                idle_advertising = FAST_DURATION_MS != BLE_HS_FOREVER;
#endif
            }
            connection_handle = BLE_HS_CONN_HANDLE_NONE;
            report_state(0, 0);
            schedule_restart(1);
        }
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (connection_handle == BLE_HS_CONN_HANDLE_NONE) {
            if (FAST_DURATION_MS != BLE_HS_FOREVER && event->adv_complete.reason == BLE_HS_ETIMEOUT) {
                idle_advertising = true;
            }
            const int reason = event->adv_complete.reason;
            report_state(reason == BLE_HS_ETIMEOUT ? 0 : reason, 0);
            // A successful completion can precede CONNECT. Allow the connection
            // event to cancel the fallback, but recover if it never arrives.
            schedule_restart(reason == 0 ? ble_npl_time_ms_to_ticks32(RETRY_MS) : 1);
        }
        break;
    }
}
