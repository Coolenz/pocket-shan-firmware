#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum { NOSE_NO_GESTURE, NOSE_SHORT_PRESS, NOSE_LONG_PRESS, NOSE_RECORD_RELEASE } nose_gesture_t;
typedef enum { NOSE_IDLE, NOSE_GUIDING, NOSE_RECORDING } nose_mode_t;

typedef struct {
    uint32_t pressed_at;
    nose_mode_t mode;
    bool pending;
    bool recording_held;
} nose_t;

bool nose_set_mode(nose_t *nose, nose_mode_t mode);
nose_gesture_t nose_gesture(nose_t *nose, bool pressed, bool down, uint32_t now);
