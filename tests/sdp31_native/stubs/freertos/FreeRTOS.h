#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef uint32_t TickType_t;
typedef bool portMUX_TYPE;

#define portMUX_INITIALIZER_UNLOCKED false
#define portMAX_DELAY UINT32_MAX
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms) / 10)
#define pdPASS 1
#define pdTRUE 1

void portENTER_CRITICAL(portMUX_TYPE *mutex);
void portEXIT_CRITICAL(portMUX_TYPE *mutex);
