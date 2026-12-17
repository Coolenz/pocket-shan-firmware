#pragma once

#include <assert.h>
#include <stdbool.h>

typedef struct { bool held; } portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED {false}

static inline void portENTER_CRITICAL(portMUX_TYPE *lock)
{
    assert(!lock->held);
    lock->held = true;
}

static inline void portEXIT_CRITICAL(portMUX_TYPE *lock)
{
    assert(lock->held);
    lock->held = false;
}
