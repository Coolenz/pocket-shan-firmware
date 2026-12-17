#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ble_advertising.h"
#include "connectivity_ble.h"
#include "esp_log.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "services/gap/ble_svc_gap.h"

enum { ADDRESS_TYPE = 1, OTHER_ADDRESS_TYPE = 0, CONNECTION = 7, RETRY_MS = 250 };

static const ble_uuid128_t canteen = { .type = 128, .value = {0x17, 0xae, 0x01} };
static const ble_uuid128_t toy = { .type = 128, .value = {0x04, 0x47, 0xb9} };
static struct ble_npl_eventq host_event_queue = { .initialized = true };
static struct ble_npl_callout *restart_callout;
static ble_gap_event_fn *controller_callback;
static void *controller_callback_arg;
static unsigned start_calls;
static unsigned fields_calls;
static unsigned scan_calls;
static uint16_t interval_units;
static int32_t duration_ms;
static uint8_t address_type;
static ble_npl_time_t now_ms;
static int start_error;
static bool in_gap_callback;
static bool in_timer_callback;
static bool synced = true;
static bool advertising;
static unsigned startup_completions;
static int startup_result;

static int on_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    assert(!in_gap_callback);
    in_gap_callback = true;
    ble_advertising_on_event(event);
    in_gap_callback = false;
    return 0;
}

void test_esp_log(const char *tag, const char *message, ...)
{
    assert(tag && message);
}

const char *ble_svc_gap_device_name(void)
{
    return "Zhihu-S3";
}

int ble_hs_synced(void)
{
    return synced;
}

int ble_hs_id_copy_addr(uint8_t type, uint8_t *address, int *is_nrpa)
{
    assert(synced && type <= 1 && !is_nrpa);
    memcpy(address, (uint8_t[]){1, 2, 3, 4, 5, type}, 6);
    return 0;
}

static connectivity_ble_status_t snapshot(void)
{
    connectivity_ble_status_t value;
    assert(connectivity_ble_get_status(&value));
    assert(value.advertising == advertising && value.synced == synced);
    assert(!value.connected || !advertising);
    assert(!!value.interval_ms == advertising);
    return value;
}

int ble_gap_adv_active(void)
{
    return advertising;
}

int ble_gap_adv_stop(void)
{
    assert(advertising && synced && !in_gap_callback && !in_timer_callback);
    advertising = false;
    return 0;
}

int ble_gap_adv_set_fields(const struct ble_hs_adv_fields *fields)
{
    assert(!in_gap_callback && !in_timer_callback && !advertising);
    assert(fields->flags == (BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP));
    assert(fields->num_uuids128 == 1 && !fields->uuids128_is_complete);
    assert(fields->uuids128->type == canteen.type);
    assert(memcmp(fields->uuids128->value, canteen.value, sizeof(canteen.value)) == 0);
    assert(fields->name_is_complete && fields->name_len == strlen(ble_svc_gap_device_name()));
    assert(memcmp(fields->name, ble_svc_gap_device_name(), fields->name_len) == 0);
    ++fields_calls;
    return 0;
}

int ble_gap_adv_rsp_set_fields(const struct ble_hs_adv_fields *fields)
{
    assert(!in_gap_callback && !in_timer_callback && !advertising);
    assert(fields->num_uuids128 == 1 && fields->uuids128_is_complete);
    assert(fields->uuids128->type == toy.type);
    assert(memcmp(fields->uuids128->value, toy.value, sizeof(toy.value)) == 0);
    assert(fields->name_len == 0);
    ++scan_calls;
    return 0;
}

int ble_gap_adv_start(uint8_t own_addr_type, const ble_addr_t *direct_addr, int32_t duration,
                      const struct ble_gap_adv_params *params, ble_gap_event_fn *callback, void *arg)
{
    assert(!in_gap_callback && !in_timer_callback && !advertising && synced);
    assert(direct_addr == NULL && callback == on_gap_event);
    assert(params->conn_mode == BLE_GAP_CONN_MODE_UND && params->disc_mode == BLE_GAP_DISC_MODE_GEN);
    assert(params->itvl_min == params->itvl_max && fields_calls && scan_calls);
    ++start_calls;
    interval_units = params->itvl_min;
    duration_ms = duration;
    address_type = own_addr_type;
    if (start_error) {
        const int result = start_error;
        start_error = 0;
        return result;
    }
    controller_callback = callback;
    controller_callback_arg = arg;
    advertising = true;
    return 0;
}

struct ble_npl_eventq *nimble_port_get_dflt_eventq(void)
{
    return &host_event_queue;
}

void ble_npl_event_init(struct ble_npl_event *event, ble_npl_event_fn *callback, void *arg)
{
    *event = (struct ble_npl_event){ .callback = callback, .arg = arg };
}

void ble_npl_event_deinit(struct ble_npl_event *event)
{
    assert(event->callback && host_event_queue.queued != event);
    event->callback = NULL;
}

void ble_npl_eventq_put(struct ble_npl_eventq *queue, struct ble_npl_event *event)
{
    assert(queue == &host_event_queue && queue->initialized);
    assert(!in_gap_callback);
    assert(!queue->queued || queue->queued == event);
    queue->queued = event;
}

void ble_npl_eventq_remove(struct ble_npl_eventq *queue, struct ble_npl_event *event)
{
    assert(queue == &host_event_queue && queue->initialized && event->callback);
    if (queue->queued == event) queue->queued = NULL;
}

int ble_npl_callout_init(struct ble_npl_callout *callout, struct ble_npl_eventq *queue,
                         ble_npl_event_fn *callback, void *arg)
{
    assert(queue == NULL);
    *callout = (struct ble_npl_callout){0};
    ble_npl_event_init(&callout->event, callback, arg);
    restart_callout = callout;
    return BLE_NPL_OK;
}

ble_npl_error_t ble_npl_callout_reset(struct ble_npl_callout *callout, ble_npl_time_t ticks)
{
    assert(callout == restart_callout && ticks > 0);
    callout->active = true;
    callout->deadline = now_ms + ticks;
    return BLE_NPL_OK;
}

void ble_npl_callout_stop(struct ble_npl_callout *callout)
{
    assert(callout == restart_callout);
    callout->active = false;
}

void ble_npl_callout_deinit(struct ble_npl_callout *callout)
{
    assert(callout == restart_callout && !callout->active);
    ble_npl_event_deinit(&callout->event);
    restart_callout = NULL;
}

ble_npl_time_t ble_npl_time_ms_to_ticks32(uint32_t ms)
{
    return ms;
}

ble_npl_time_t ble_npl_time_get(void)
{
    return now_ms;
}

static void report_startup(int result)
{
    assert(!in_timer_callback);
    ++startup_completions;
    startup_result = result;
}

static struct ble_npl_event *expire_callout(void)
{
    assert(restart_callout->active && restart_callout->deadline > now_ms);
    now_ms = restart_callout->deadline;
    restart_callout->active = false;
    const unsigned previous_starts = start_calls;
    in_timer_callback = true;
    restart_callout->event.callback(&restart_callout->event);
    in_timer_callback = false;
    struct ble_npl_event *queued = host_event_queue.queued;
    host_event_queue.queued = NULL;
    assert(queued && start_calls == previous_starts);
    return queued;
}

static void expect_restart(ble_npl_time_t delay)
{
    assert(restart_callout->active && restart_callout->deadline == now_ms + delay);
    struct ble_npl_event *event = expire_callout();
    event->callback(event);
}

static void deliver(struct ble_gap_event event)
{
    assert(controller_callback);
    if (event.type == BLE_GAP_EVENT_CONNECT || event.type == BLE_GAP_EVENT_ADV_COMPLETE) {
        advertising = false;
    }
    assert(controller_callback(&event, controller_callback_arg) == 0);
}

static void expect_fast_or_fixed(void)
{
    assert(advertising);
    assert(interval_units == 160);
    assert(snapshot().interval_ms == 100 && !snapshot().last_error);
#ifdef TEST_ADAPTIVE_ADVERTISING
    assert(duration_ms == 30000);
#else
    assert(duration_ms == BLE_HS_FOREVER);
#endif
}

static void expect_idle_or_fixed(void)
{
    assert(advertising && duration_ms == BLE_HS_FOREVER);
#ifdef CONFIG_TOY_BLE_FAST_RECONNECT
    assert(interval_units == 400 && snapshot().interval_ms == 250);
#elif defined(TEST_ADAPTIVE_ADVERTISING)
    assert(interval_units == 1600);
#else
    assert(interval_units == 160);
#endif
}

static void expect_reconnect(void)
{
#ifdef CONFIG_TOY_BLE_FAST_RECONNECT
    expect_fast_or_fixed();
#else
    expect_idle_or_fixed();
#endif
}

static void on_advertising_timeout(void)
{
    const unsigned previous_starts = start_calls;
    deliver((struct ble_gap_event){ .type = BLE_GAP_EVENT_ADV_COMPLETE,
                                    .adv_complete.reason = BLE_HS_ETIMEOUT });
    assert(start_calls == previous_starts);
}

static void on_connect(int status)
{
    deliver((struct ble_gap_event){ .type = BLE_GAP_EVENT_CONNECT,
                                    .connect = { .status = status, .conn_handle = CONNECTION } });
}

static void on_disconnect(uint16_t conn_handle)
{
    deliver((struct ble_gap_event){ .type = BLE_GAP_EVENT_DISCONNECT, .disconnect.conn.conn_handle = conn_handle });
}

static void test_phases_and_connections(void)
{
    ble_advertising_sync(ADDRESS_TYPE, report_startup);
    assert(startup_completions == 1 && startup_result == 0 && address_type == ADDRESS_TYPE);
    assert(start_calls == 1 && !restart_callout->active);
    expect_fast_or_fixed();
    const connectivity_ble_status_t first = snapshot();
    assert(first.starts == 1 && !first.connected);
    assert(!memcmp(first.address, (uint8_t[]){ADDRESS_TYPE, 5, 4, 3, 2, 1}, 6));

    on_connect(BLE_HS_EBUSY);
    assert(snapshot().last_error == BLE_HS_EBUSY);
    expect_restart(1);
    expect_fast_or_fixed();

#ifdef TEST_ADAPTIVE_ADVERTISING
    on_advertising_timeout();
    expect_restart(1);
    expect_idle_or_fixed();
#else
    expect_idle_or_fixed();
#endif

    deliver((struct ble_gap_event){ .type = BLE_GAP_EVENT_ADV_COMPLETE, .adv_complete.reason = 0 });
    expect_restart(RETRY_MS);
    expect_idle_or_fixed();
    const unsigned previous_starts = start_calls;
    deliver((struct ble_gap_event){ .type = BLE_GAP_EVENT_ADV_COMPLETE, .adv_complete.reason = 0 });
    assert(restart_callout->active);
    on_connect(0);
    assert(snapshot().connected && snapshot().starts == previous_starts);
    assert(!advertising && !restart_callout->active && start_calls == previous_starts);
    on_disconnect(CONNECTION + 1);
    assert(!restart_callout->active);
    on_disconnect(CONNECTION);
    assert(!snapshot().connected);
    assert(!advertising && start_calls == previous_starts);
    expect_restart(1);
    expect_reconnect();

    on_connect(BLE_HS_EBUSY);
    expect_restart(1);
    expect_reconnect();
}

static void press_nose(void)
{
    connectivity_ble_request_discovery();
    struct ble_npl_event *queued = host_event_queue.queued;
    host_event_queue.queued = NULL;
    assert(queued);
    queued->callback(queued);
}

static void test_nose_discovery(void)
{
    on_advertising_timeout();
    expect_restart(1);
    expect_idle_or_fixed();
    press_nose();
#ifdef TEST_ADAPTIVE_ADVERTISING
    expect_restart(1);
#endif
    expect_fast_or_fixed();
    press_nose();
    assert(advertising && !restart_callout->active);
    on_connect(0);
    press_nose();
    assert(snapshot().connected && !restart_callout->active);
    on_disconnect(CONNECTION);
    expect_restart(1);
}

static void test_retry_and_reset(void)
{
    start_error = BLE_HS_EAGAIN;
    on_advertising_timeout();
    expect_restart(1);
    assert(!advertising);
    expect_restart(RETRY_MS);
    expect_idle_or_fixed();

    on_advertising_timeout();
    struct ble_npl_event *stale = expire_callout();
    const unsigned previous_starts = start_calls;
    synced = false;
    ble_advertising_reset();
    assert(!snapshot().connected && !snapshot().synced);
    assert(!restart_callout->active);
    stale->callback(stale);
    assert(!advertising && start_calls == previous_starts);

    synced = true;
    ble_advertising_sync(OTHER_ADDRESS_TYPE, NULL);
    assert(address_type == OTHER_ADDRESS_TYPE);
    assert(snapshot().address[0] == OTHER_ADDRESS_TYPE);
    expect_fast_or_fixed();
    assert(start_calls == previous_starts + 1);
    stale->callback(stale);
    assert(start_calls == previous_starts + 1);

    on_advertising_timeout();
    struct ble_npl_event *pending = expire_callout();
    on_connect(0);
    pending->callback(pending);
    assert(!restart_callout->active && !advertising && start_calls == previous_starts + 1);
    on_disconnect(CONNECTION);
    expect_restart(1);
    expect_reconnect();
}

static void test_disconnect_without_preceding_connect(void)
{
    const unsigned previous_starts = start_calls;
    on_disconnect(CONNECTION);
    assert(advertising && !restart_callout->active && start_calls == previous_starts);

    advertising = false;
    on_disconnect(CONNECTION);
    assert(!advertising && start_calls == previous_starts);
    expect_restart(1);
    expect_reconnect();
}

static void test_runtime_controller_backoff(void)
{
    const unsigned completions = startup_completions;
    const unsigned retry_delays[] = {250, 500, 1000, 2000, 4000, 4000};
    start_error = BLE_HS_ETIMEOUT;
    on_advertising_timeout();
    expect_restart(1);
    for (unsigned i = 0; i < sizeof(retry_delays) / sizeof(retry_delays[0]); ++i) {
        assert(!advertising);
        start_error = BLE_HS_ETIMEOUT;
        expect_restart(retry_delays[i]);
    }
    expect_restart(4000);
    expect_idle_or_fixed();
    assert(!restart_callout->active && startup_completions == completions);

    start_error = BLE_HS_ETIMEOUT;
    on_advertising_timeout();
    expect_restart(1);
    expect_restart(RETRY_MS);
    expect_idle_or_fixed();
}

static void test_invalid_parameter_is_not_retried(void)
{
    start_error = BLE_HS_EINVAL;
    on_advertising_timeout();
    expect_restart(1);
    assert(!advertising && !restart_callout->active);
}

static void test_initial_retry_and_permanent_error(void)
{
    unsigned completions = startup_completions;
    start_error = BLE_HS_EBUSY;
    ble_advertising_sync(ADDRESS_TYPE, report_startup);
    assert(!advertising && startup_completions == completions);
    expect_restart(RETRY_MS);
    ++completions;
    assert(advertising && startup_completions == completions && startup_result == 0);
    assert(!restart_callout->active);

    advertising = false;
    start_error = BLE_HS_EINVAL;
    ble_advertising_sync(ADDRESS_TYPE, report_startup);
    assert(!advertising && !restart_callout->active);
    assert(startup_completions == completions + 1 && startup_result == BLE_HS_EINVAL);
}

static void test_bounded_startup_attempts(void)
{
    const unsigned completions = startup_completions;
    const unsigned starts = start_calls;
    const ble_npl_time_t started_at = now_ms;
    start_error = BLE_HS_ENOMEM;
    ble_advertising_sync(ADDRESS_TYPE, report_startup);
    for (unsigned i = 0; i < 15; ++i) {
        assert(startup_completions == completions && !advertising);
        start_error = BLE_HS_ENOMEM;
        expect_restart(RETRY_MS);
    }
    assert(start_calls == starts + 16 && now_ms - started_at == 3750);
    assert(!restart_callout->active && !advertising);
    assert(startup_completions == completions + 1 && startup_result == BLE_HS_ENOMEM);
}

static void test_reset_cancels_startup_callback_and_old_timer(void)
{
    const unsigned completions = startup_completions;
    start_error = BLE_HS_EAGAIN;
    ble_advertising_sync(ADDRESS_TYPE, report_startup);
    struct ble_npl_event *stale = expire_callout();
    ble_advertising_reset();
    stale->callback(stale);
    assert(startup_completions == completions && !advertising && !restart_callout->active);

    start_error = BLE_HS_EBUSY;
    ble_advertising_sync(OTHER_ADDRESS_TYPE, report_startup);
    const unsigned starts = start_calls;
    stale->callback(stale);
    assert(start_calls == starts && startup_completions == completions && !advertising);
    expect_restart(RETRY_MS);
    assert(advertising && address_type == OTHER_ADDRESS_TYPE && startup_completions == completions + 1);
    assert(startup_result == 0);

    advertising = false;
    start_error = BLE_HS_EBUSY;
    ble_advertising_sync(ADDRESS_TYPE, NULL);
    assert(!advertising && startup_completions == completions + 1);
    expect_restart(RETRY_MS);
    assert(advertising && startup_completions == completions + 1);
}

int main(void)
{
    connectivity_ble_status_t status;
    assert(!connectivity_ble_get_status(&status) && !connectivity_ble_get_status(NULL));
    assert(ble_advertising_init(&canteen, &toy, on_gap_event) == 0);
    test_phases_and_connections();
    test_nose_discovery();
    test_disconnect_without_preceding_connect();
    test_retry_and_reset();
    test_runtime_controller_backoff();
    test_invalid_parameter_is_not_retried();
    test_initial_retry_and_permanent_error();
    test_bounded_startup_attempts();
    test_reset_cancels_startup_callback_and_old_timer();
    const connectivity_ble_status_t before_sleep = snapshot();
    assert(before_sleep.advertising && !before_sleep.connected);
    advertising = false;
    connectivity_ble_request_discovery();
    assert(host_event_queue.queued);
    ble_advertising_pause(true);
    ble_advertising_deinit();
    assert(!host_event_queue.queued);
    assert(!restart_callout && connectivity_ble_get_status(&status));
    assert(!status.synced && !status.connected && !status.advertising && !status.interval_ms);
    assert(!memcmp(status.address, before_sleep.address, 6));
    connectivity_ble_request_discovery();
    assert(!host_event_queue.queued);
    assert(ble_advertising_init(&canteen, &toy, on_gap_event) == 0);
    ble_advertising_sync(ADDRESS_TYPE, NULL);
    assert(snapshot().advertising && snapshot().starts == before_sleep.starts + 1);
#ifdef TEST_ADAPTIVE_ADVERTISING
    puts("Adaptive BLE advertising passed: fast/idle intervals, startup retry, reconnects and reset");
#else
    puts("Fixed BLE advertising passed: fixed interval, startup retry, reconnects and reset");
#endif
    return 0;
}
