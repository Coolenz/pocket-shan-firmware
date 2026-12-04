#include "clip_delete.h"

enum { CONFIRM_WINDOW_MS = 15000, HOLD_MS = 2000 };

bool clip_delete_confirm(clip_delete_t *request, uint32_t now, uint32_t session, bool idle, bool down)
{
    if (request->state != CLIP_DELETE_WAITING) {
        return false;
    }
    if (!idle || session != request->session || session == 0) {
        request->state = CLIP_DELETE_CANCELED;
        return false;
    }
    if (now - request->requested_at >= CONFIRM_WINDOW_MS) {
        request->state = CLIP_DELETE_EXPIRED;
        return false;
    }
    if (!down) {
        const bool confirmed = request->holding && now - request->pressed_at >= HOLD_MS;
        request->saw_release = true;
        request->holding = false;
        return confirmed;
    }
    if (request->saw_release && !request->holding) {
        request->holding = true;
        request->pressed_at = now;
    }
    return false;
}
