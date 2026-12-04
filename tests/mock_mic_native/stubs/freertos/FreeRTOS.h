#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef uint32_t TickType_t;

typedef struct {
    bool locked;
} portMUX_TYPE;

#define portMUX_INITIALIZER_UNLOCKED {false}

void portENTER_CRITICAL(portMUX_TYPE *lock);
void portEXIT_CRITICAL(portMUX_TYPE *lock);
