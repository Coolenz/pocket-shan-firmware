#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int esp_err_t;
enum {
    ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_NO_MEM = 0x101, ESP_ERR_INVALID_ARG = 0x102,
    ESP_ERR_INVALID_STATE = 0x103, ESP_ERR_INVALID_SIZE = 0x104, ESP_ERR_NOT_FOUND = 0x105,
    ESP_ERR_NOT_SUPPORTED = 0x106, ESP_ERR_TIMEOUT = 0x107, ESP_ERR_NOT_FINISHED = 0x10c,
    ESP_ERR_NOT_ALLOWED = 0x10d,
};

const char *esp_err_to_name(esp_err_t error);

typedef uint32_t TickType_t;
typedef uint32_t EventBits_t;
typedef unsigned StaticEventGroup_t;
typedef void *EventGroupHandle_t;
typedef void *QueueHandle_t;
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
typedef bool portMUX_TYPE;

#define BIT0 1u
#define BIT1 2u
#define BIT2 4u
#define BIT3 8u
#define portMAX_DELAY UINT32_MAX
#define pdMS_TO_TICKS(ms) ((ms) / 10)
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define portMUX_INITIALIZER_UNLOCKED false

void portENTER_CRITICAL(portMUX_TYPE *lock);
void portEXIT_CRITICAL(portMUX_TYPE *lock);
EventGroupHandle_t xEventGroupCreateStatic(StaticEventGroup_t *storage);
EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits);
EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t bits);
EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t bits, int clear, int wait_all, TickType_t timeout);
QueueHandle_t xQueueCreate(unsigned entries, size_t size);
void vQueueDelete(QueueHandle_t queue);
int xQueueOverwrite(QueueHandle_t queue, const void *entry);
int xQueueSend(QueueHandle_t queue, const void *entry, TickType_t wait);
int xQueueReceive(QueueHandle_t queue, void *entry, TickType_t wait);
int xTaskCreate(TaskFunction_t task, const char *name, unsigned stack, void *arg, unsigned priority, TaskHandle_t *handle);
void vTaskDelete(TaskHandle_t task);
void vTaskDelay(TickType_t delay);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
void xTaskNotifyGive(TaskHandle_t task);
uint32_t ulTaskNotifyTake(int clear, TickType_t wait);

enum {
    BLE_HS_CONN_HANDLE_NONE = UINT16_MAX, BLE_HS_ENOTCONN = 7, BLE_HS_ENOMEM = 6,
    BLE_HS_EBUSY = 15, BLE_HS_EAGAIN = 1,
    BLE_ATT_ERR_VALUE_NOT_ALLOWED = 0x13, BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN = 0x0d,
    BLE_ATT_ERR_UNLIKELY = 0x0e,
    BLE_ATT_ERR_INSUFFICIENT_RES = 0x11, BLE_ATT_MTU_MAX = 527,
    BLE_GAP_EVENT_CONNECT = 0, BLE_GAP_EVENT_DISCONNECT = 1, BLE_GAP_EVENT_SUBSCRIBE = 14,
    BLE_GATT_ACCESS_OP_READ_CHR = 0, BLE_GATT_SVC_TYPE_PRIMARY = 1,
    BLE_GATT_CHR_F_READ = 1, BLE_GATT_CHR_F_WRITE = 2, BLE_GATT_CHR_F_NOTIFY = 4,
};
typedef struct { uint8_t type; } ble_uuid_t;
typedef struct { ble_uuid_t u; uint8_t value[16]; } ble_uuid128_t;
#define BLE_UUID128_INIT(...) {.value = {__VA_ARGS__}}
#define BLE_UUID128_DECLARE(...) (&(const ble_uuid128_t){.value = {__VA_ARGS__}}.u)
#define BLE_UUID128(uuid) ((const ble_uuid128_t *)(uuid))

struct ble_gap_event {
    int type;
    union {
        struct { int status; uint16_t conn_handle; } connect;
        struct { struct { uint16_t conn_handle; } conn; } disconnect;
        struct { uint16_t attr_handle, conn_handle; bool cur_notify, prev_notify; } subscribe;
    };
};
typedef int ble_gap_event_fn(struct ble_gap_event *event, void *arg);
struct os_mbuf { uint8_t bytes[BLE_ATT_MTU_MAX]; size_t size; };
struct ble_gatt_access_ctxt { int op; struct os_mbuf *om; };
struct ble_gatt_chr_def {
    const ble_uuid_t *uuid;
    unsigned flags;
    int (*access_cb)(uint16_t, uint16_t, struct ble_gatt_access_ctxt *, void *);
    void *arg;
    uint16_t *val_handle;
};
struct ble_gatt_svc_def { unsigned type; const ble_uuid_t *uuid; const struct ble_gatt_chr_def *characteristics; };
extern struct ble_hs_callbacks { void (*reset_cb)(int); void (*sync_cb)(void); } ble_hs_cfg;

uint16_t ble_att_mtu(uint16_t connection);
int ble_gap_adv_stop(void);
int os_mbuf_append(struct os_mbuf *mbuf, const void *data, size_t size);
int ble_hs_mbuf_to_flat(const struct os_mbuf *mbuf, void *buffer, size_t capacity, uint16_t *length);
struct os_mbuf *ble_hs_mbuf_from_flat(const void *data, size_t size);
int ble_gatts_notify_custom(uint16_t connection, uint16_t attribute, struct os_mbuf *mbuf);
int ble_gatts_count_cfg(const struct ble_gatt_svc_def *services);
int ble_gatts_add_svcs(const struct ble_gatt_svc_def *services);
void ble_gatts_chr_updated(uint16_t attribute);
int ble_hs_id_infer_auto(int privacy, uint8_t *type);
int ble_hs_util_ensure_addr(int privacy);
void ble_svc_gap_init(void);
void ble_svc_gatt_init(void);
int ble_svc_gap_device_name_set(const char *name);

struct ble_npl_event { void (*callback)(struct ble_npl_event *); };
struct ble_npl_eventq { struct ble_npl_event *event; };
void ble_npl_event_init(struct ble_npl_event *event, void (*callback)(struct ble_npl_event *), void *arg);
void ble_npl_event_deinit(struct ble_npl_event *event);
void ble_npl_eventq_put(struct ble_npl_eventq *queue, struct ble_npl_event *event);
struct ble_npl_eventq *nimble_port_get_dflt_eventq(void);
esp_err_t nimble_port_init(void);
esp_err_t nimble_port_deinit(void);
int nimble_port_stop(void);
void nimble_port_run(void);
void nimble_port_freertos_init(TaskFunction_t host);
void nimble_port_freertos_deinit(void);

void test_ble_log(const char *tag, const char *message, ...);
#define ESP_LOGE(...) test_ble_log(__VA_ARGS__)
#define ESP_LOGW(...) test_ble_log(__VA_ARGS__)
