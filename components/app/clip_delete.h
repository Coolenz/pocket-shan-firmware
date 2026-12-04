#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    CLIP_DELETE_NONE,
    CLIP_DELETE_WAITING,
    CLIP_DELETE_DONE,
    CLIP_DELETE_CANCELED,
    CLIP_DELETE_EXPIRED,
    CLIP_DELETE_FAILED,
} clip_delete_state_t;

typedef struct {
    uint32_t id, token, session, requested_at, pressed_at;
    clip_delete_state_t state;
    bool saw_release, holding;
} clip_delete_t;

// The matching link, idle state, and a fresh physical hold followed by release are required.
bool clip_delete_confirm(clip_delete_t *request, uint32_t now, uint32_t session, bool idle, bool down);
