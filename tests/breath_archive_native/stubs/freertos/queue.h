#pragma once

#include <stddef.h>
#include "freertos/FreeRTOS.h"

typedef struct {
    uint8_t *bytes;
    size_t capacity, item_size, first, count;
} StaticQueue_t;
typedef StaticQueue_t *QueueHandle_t;

QueueHandle_t xQueueCreateStatic(unsigned capacity, size_t item_size, uint8_t *bytes, StaticQueue_t *queue);
BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait);
BaseType_t xQueuePeek(QueueHandle_t queue, void *item, TickType_t wait);
BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait);
