#include "nose.h"
#include "interaction_profile.h"

enum { START_RECORD_HOLD_MS = 1000, EXIT_GUIDE_HOLD_MS = 2000 };

bool nose_set_mode(nose_t *nose, nose_mode_t mode)
{
    if (mode == nose->mode) {
        return false;
    }
    nose->mode = mode;
    nose->pending = false;
    if (mode != NOSE_RECORDING) {
        nose->recording_held = false;
    }
    return true;
}

nose_gesture_t nose_gesture(nose_t *nose, bool pressed, bool down, uint32_t now)
{
    if (nose->mode == NOSE_RECORDING) {
        // Only the press that started this recording owns its release.
        if (nose->recording_held && !down) {
            nose->recording_held = false;
            return NOSE_RECORD_RELEASE;
        }
        return NOSE_NO_GESTURE;
    }
    if (pressed) {
        nose->pressed_at = now;
        nose->pending = true;
    }
    if (!nose->pending) {
        return NOSE_NO_GESTURE;
    }
    const uint32_t hold_ms = (CANTEEN_V12 || nose->mode == NOSE_IDLE) ? START_RECORD_HOLD_MS : EXIT_GUIDE_HOLD_MS;
    const bool held = now - nose->pressed_at >= hold_ms;
    if (!down || held) {
        nose->pending = false;
        // A late poll must never start an unattended recording after release.
        if (held && !down && (CANTEEN_V12 || nose->mode == NOSE_IDLE)) {
            return NOSE_NO_GESTURE;
        }
        return held ? NOSE_LONG_PRESS : NOSE_SHORT_PRESS;
    }
    return NOSE_NO_GESTURE;
}
