#pragma once

#include "freertos/FreeRTOS.h"

typedef int TimeOut_t;
typedef void (*TaskFunction_t)(void *arg);

int xTaskCreate(TaskFunction_t task, const char *name, unsigned stack, void *argument, unsigned priority, void *handle);
void vTaskDelay(TickType_t ticks);
void vTaskSetTimeOutState(TimeOut_t *state);
int xTaskCheckForTimeOut(TimeOut_t *state, TickType_t *remaining);
