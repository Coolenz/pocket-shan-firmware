#pragma once

#include <stdint.h>

typedef unsigned TickType_t;
typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef uint8_t StackType_t;

#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define portMAX_DELAY (~(TickType_t)0)
#define pdMS_TO_TICKS(ms) ((TickType_t)((ms) / 10))
