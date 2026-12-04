#include <assert.h>
#include <stdio.h>

#include "clip_delete.h"

enum { SESSION = 10 };

static clip_delete_t pending(uint32_t now)
{
    return (clip_delete_t){.state = CLIP_DELETE_WAITING, .session = SESSION, .requested_at = now};
}

static void test_fresh_hold(void)
{
    clip_delete_t request = pending(500);
    assert(!clip_delete_confirm(&request, 500, SESSION, true, true));
    assert(!clip_delete_confirm(&request, 2800, SESSION, true, true));
    assert(!clip_delete_confirm(&request, 2820, SESSION, true, false));
    assert(!clip_delete_confirm(&request, 2900, SESSION, true, true));
    assert(!clip_delete_confirm(&request, 4899, SESSION, true, false));
    assert(!clip_delete_confirm(&request, 5000, SESSION, true, true));
    assert(!clip_delete_confirm(&request, 7500, SESSION, true, true));
    assert(clip_delete_confirm(&request, 7520, SESSION, true, false));
}

static void test_timeout(void)
{
    clip_delete_t request = pending(UINT32_MAX - 300);
    assert(!clip_delete_confirm(&request, UINT32_MAX - 250, SESSION, true, false));
    assert(!clip_delete_confirm(&request, UINT32_MAX - 200, SESSION, true, true));
    assert(clip_delete_confirm(&request, 1900, SESSION, true, false));

    request = pending(1000);
    assert(!clip_delete_confirm(&request, 1000, SESSION, true, false));
    assert(!clip_delete_confirm(&request, 13000, SESSION, true, true));
    assert(!clip_delete_confirm(&request, 16000, SESSION, true, false));
    assert(request.state == CLIP_DELETE_EXPIRED);
}

static void test_session_and_activity(void)
{
    for (int condition = 0; condition < 2; ++condition) {
        clip_delete_t request = pending(0);
        assert(!clip_delete_confirm(&request, 0, SESSION, true, false));
        assert(!clip_delete_confirm(&request, 20, SESSION, true, true));
        const uint32_t session = condition ? SESSION : SESSION + 1;
        const bool idle = condition == 0;
        assert(!clip_delete_confirm(&request, 2500, session, idle, false));
        assert(request.state == CLIP_DELETE_CANCELED);
        assert(!clip_delete_confirm(&request, 2520, SESSION, true, false));
    }
}

int main(void)
{
    test_fresh_hold();
    test_timeout();
    test_session_and_activity();
    puts("Physical hold, release, deadline, session and busy checks passed");
    return 0;
}
