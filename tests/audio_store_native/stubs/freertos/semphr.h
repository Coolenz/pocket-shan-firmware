#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef bool StaticSemaphore_t;
typedef StaticSemaphore_t *SemaphoreHandle_t;

SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *mutex);
bool xSemaphoreTake(SemaphoreHandle_t mutex, uint32_t timeout);
void xSemaphoreGive(SemaphoreHandle_t mutex);
