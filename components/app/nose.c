#include "nose.h"

#include "interaction_profile.h"

enum { START_RECORD_HOLD_MS = 1000, EXIT_MODE_HOLD_MS = 2000, DOUBLE_PRESS_MS = 400 };

bool nose_set_mode(nose_t *nose, nose_mode_t mode)
{
    if (mode == nose->mode) {
        return false;
    }
    nose->mode = mode;
    nose->pending = false;
    nose->awaiting_second = false;
    return true;
}

static nose_gesture_t pocket_gesture(nose_t *nose, bool pressed, bool down, uint32_t now)
{
    // Measure between debounced down edges. The first tap must have been released.
    if (now - nose->pressed_at > DOUBLE_PRESS_MS) {
        nose->suppress_followup = false;
        if (nose->awaiting_second) {
            nose->awaiting_second = false;
            return NOSE_SHORT_PRESS;
        }
    }
    if (pressed && !nose->suppress_followup) {
        if (nose->awaiting_second) {
            nose->awaiting_second = false;
            // A double tap while guiding must neither end the guide nor open the microphone.
            return nose->mode == NOSE_IDLE ? NOSE_DOUBLE_PRESS : NOSE_NO_GESTURE;
        }
        nose->pressed_at = now;
        nose->pending = true;
    }
    if (!nose->pending || down) {
        return NOSE_NO_GESTURE;
    }
    nose->pending = false;
    const uint32_t held = now - nose->pressed_at;
    if (nose->mode == NOSE_RECORDING) {
        // Stop without waiting. Ignore the tail of a double tap even if saving is already done.
        nose->suppress_followup = held <= DOUBLE_PRESS_MS;
        return NOSE_SHORT_PRESS;
    }
    if (held >= START_RECORD_HOLD_MS && nose->mode == NOSE_IDLE) {
        return NOSE_NO_GESTURE;
    }
    if (held >= DOUBLE_PRESS_MS) {
        return NOSE_SHORT_PRESS;
    }
    nose->awaiting_second = true;
    return NOSE_NO_GESTURE;
}

nose_gesture_t nose_gesture(nose_t *nose, bool pressed, bool down, uint32_t now)
{
    if (TOY_V7_CONTROLS) {
        return pocket_gesture(nose, pressed, down, now);
    }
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
