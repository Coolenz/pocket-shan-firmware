#pragma once

#include "freertos/FreeRTOS.h"

typedef void (*TaskFunction_t)(void *arg);
typedef void *TaskHandle_t;

int xTaskCreate(TaskFunction_t main, const char *name, unsigned stack_bytes, void *arg,
                unsigned priority, TaskHandle_t *task);
void xTaskNotifyGive(TaskHandle_t task);
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks);
