#pragma once

#include <test_platform.h>

typedef unsigned StaticSemaphore_t;
typedef void *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *storage);
int xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t wait);
void xSemaphoreGive(SemaphoreHandle_t semaphore);
