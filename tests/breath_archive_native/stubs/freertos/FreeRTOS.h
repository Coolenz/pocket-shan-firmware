#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef int BaseType_t;
typedef uint32_t TickType_t;
typedef struct { bool locked; } portMUX_TYPE;

#define portMUX_INITIALIZER_UNLOCKED {false}
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS pdTRUE
#define pdMS_TO_TICKS(ms) (ms)
#define portMAX_DELAY UINT32_MAX

void portENTER_CRITICAL(portMUX_TYPE *lock);
void portEXIT_CRITICAL(portMUX_TYPE *lock);
