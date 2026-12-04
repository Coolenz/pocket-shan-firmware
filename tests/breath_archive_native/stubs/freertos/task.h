#pragma once

#include "freertos/FreeRTOS.h"

typedef TickType_t TimeOut_t;
typedef void (*TaskFunction_t)(void *arg);

BaseType_t xTaskCreate(TaskFunction_t task, const char *name, unsigned stack, void *argument, unsigned priority, void *handle);
void vTaskSetTimeOutState(TimeOut_t *state);
BaseType_t xTaskCheckForTimeOut(TimeOut_t *state, TickType_t *remaining);
void vTaskDelay(TickType_t ticks);
void vTaskDelete(void *task);
