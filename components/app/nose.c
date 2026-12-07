#include "nose.h"

enum { START_RECORD_HOLD_MS = 1000, EXIT_MODE_HOLD_MS = 2000 };

bool nose_set_mode(nose_t *nose, nose_mode_t mode)
{
    if (mode == nose->mode) {
        return false;
    }
    nose->mode = mode;
    nose->pending = false;
    return true;
}

nose_gesture_t nose_gesture(nose_t *nose, bool pressed, bool down, uint32_t now)
{
    if (pressed) {
        nose->pressed_at = now;
        nose->pending = true;
    }
    if (!nose->pending) {
        return NOSE_NO_GESTURE;
    }
    const uint32_t hold_ms = nose->mode == NOSE_IDLE ? START_RECORD_HOLD_MS : EXIT_MODE_HOLD_MS;
    const bool held = now - nose->pressed_at >= hold_ms;
    if (held || !down) {
        nose->pending = false;
        return held ? NOSE_LONG_PRESS : NOSE_SHORT_PRESS;
    }
    return NOSE_NO_GESTURE;
}
