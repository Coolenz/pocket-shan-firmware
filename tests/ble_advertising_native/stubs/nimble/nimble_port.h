#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef uint32_t ble_npl_time_t;
typedef enum { BLE_NPL_OK = 0, BLE_NPL_ERROR = 1 } ble_npl_error_t;

struct ble_npl_event;
typedef void ble_npl_event_fn(struct ble_npl_event *event);

struct ble_npl_event {
    ble_npl_event_fn *callback;
    void *arg;
};

struct ble_npl_eventq {
    bool initialized;
    struct ble_npl_event *queued;
};

struct ble_npl_callout {
    struct ble_npl_event event;
    bool active;
    ble_npl_time_t deadline;
};

struct ble_npl_eventq *nimble_port_get_dflt_eventq(void);
void ble_npl_event_init(struct ble_npl_event *event, ble_npl_event_fn *callback, void *arg);
void ble_npl_event_deinit(struct ble_npl_event *event);
void ble_npl_eventq_put(struct ble_npl_eventq *queue, struct ble_npl_event *event);
void ble_npl_eventq_remove(struct ble_npl_eventq *queue, struct ble_npl_event *event);
int ble_npl_callout_init(struct ble_npl_callout *callout, struct ble_npl_eventq *queue,
                         ble_npl_event_fn *callback, void *arg);
ble_npl_error_t ble_npl_callout_reset(struct ble_npl_callout *callout, ble_npl_time_t ticks);
void ble_npl_callout_stop(struct ble_npl_callout *callout);
void ble_npl_callout_deinit(struct ble_npl_callout *callout);
ble_npl_time_t ble_npl_time_get(void);
ble_npl_time_t ble_npl_time_ms_to_ticks32(uint32_t ms);
