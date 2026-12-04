#include "nose.h"

enum { DOUBLE_CLICK_MS = 400 };

void nose_set_mode(nose_t *nose, nose_mode_t mode)
{
    if (mode != nose->mode) {
        nose->pending = false;
        nose->mode = mode;
    }
}

void nose_set_mode_after_input(nose_t *nose, nose_mode_t mode, nose_click_t click)
{
    if (click == NOSE_SINGLE_CLICK) {
        // A pending press retained after a single click starts a separate gesture in the new mode.
        nose->mode = mode;
    } else {
        nose_set_mode(nose, mode);
    }
}

void nose_cancel_guide_click(nose_t *nose)
{
    if (nose->mode == NOSE_GUIDING && nose->pending) {
        // The external stop handles this gesture without extending its original window.
        nose->pending = false;
        nose->consumed = true;
    }
}

void nose_consume_press(nose_t *nose, uint32_t now)
{
    if (!nose->consumed || now - nose->first_at > DOUBLE_CLICK_MS) {
        nose->first_at = now;
        nose->pending = false;
        nose->consumed = true;
    }
}

nose_click_t nose_click(nose_t *nose, bool pressed, uint32_t now)
{
    if (nose->consumed) {
        if (now - nose->first_at <= DOUBLE_CLICK_MS) {
            return NOSE_NO_CLICK;
        }
        nose->consumed = false;
    }
    if (nose->mode == NOSE_RECORDING) {
        if (!pressed) {
            return NOSE_NO_CLICK;
        }
        // A second press in the same gesture must not start an idle action after stopping.
        nose_consume_press(nose, now);
        return NOSE_SINGLE_CLICK;
    }
    if (nose->pending) {
        const uint32_t elapsed = now - nose->first_at;
        if (pressed && elapsed <= DOUBLE_CLICK_MS) {
            nose->pending = false;
            return nose->mode == NOSE_IDLE ? NOSE_DOUBLE_CLICK : NOSE_NO_CLICK;
        }
        if (elapsed >= DOUBLE_CLICK_MS) {
            nose->pending = pressed;
            nose->first_at = now;
            return NOSE_SINGLE_CLICK;
        }
    } else if (pressed) {
        nose->pending = true;
        nose->first_at = now;
    }
    return NOSE_NO_CLICK;
}
