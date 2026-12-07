#pragma once

#include "freertos/FreeRTOS.h"

typedef void (*TaskFunction_t)(void *);

int xTaskCreate(TaskFunction_t task, const char *name, unsigned stack_size,
                void *arg, int priority, void *handle);
TickType_t xTaskGetTickCount(void);
void vTaskDelete(void *task);
void vTaskDelay(TickType_t ticks);
