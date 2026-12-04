#pragma once

#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"

typedef struct {
    uint8_t *data;
    size_t capacity, used;
} StaticStreamBuffer_t;
typedef StaticStreamBuffer_t *StreamBufferHandle_t;

StreamBufferHandle_t xStreamBufferCreateStatic(size_t capacity, size_t trigger, uint8_t *data,
                                               StaticStreamBuffer_t *storage);
BaseType_t xStreamBufferReset(StreamBufferHandle_t stream);
size_t xStreamBufferReceive(StreamBufferHandle_t stream, void *data, size_t bytes, TickType_t ticks);
size_t xStreamBufferSend(StreamBufferHandle_t stream, const void *data, size_t bytes, TickType_t ticks);
size_t xStreamBufferSpacesAvailable(StreamBufferHandle_t stream);
void vStreamBufferDelete(StreamBufferHandle_t stream);
