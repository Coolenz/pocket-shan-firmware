#include "toy.h"
#include "nose.h"
#include <assert.h>
#include <stddef.h>

static void breathing(void)
{
    toy_t toy;
    const bsp_inputs_t quiet = {0};
    const uint32_t base = UINT32_MAX - 13000;
    toy_init(&toy, base);
    assert(toy_outputs(&toy, base).brightness == 0);
    assert(toy_start_nose_guide(&toy, base));
    unsigned breaths = 0;
    for (unsigned ms = 0; ms < 302500; ms += 10) {
        uint32_t now = base + ms;
        breaths += toy_step(&toy, &quiet, now, NULL);
        bsp_outputs_t out = toy_outputs(&toy, now);
        if (ms < 302000) {
            assert(!toy_update_standby(&toy, now, false));
            assert(toy_nose_seconds_left(&toy, now) == (ms < 2000 ? 300 : (302999 - ms) / 1000));
            if (ms < 2000) continue;
            unsigned phase = (ms - 2000) % 12000;
            assert(out.motor == (phase < 100));
            if (phase == 0) assert(out.brightness == 10);
            if (phase >= 4000 && phase < 6000) assert(out.brightness == 100);
        } else {
            assert(toy.phase == TOY_IDLE && breaths == 25);
            assert(out.motor == (ms < 302100 || (ms >= 302180 && ms < 302280)));
            if (ms == 302150) assert(out.brightness == 5);
            if (ms >= 302300) assert(!out.brightness);
        }
    }
    nose_t nose = {0};
    nose_set_mode(&nose, NOSE_GUIDING);
    assert(nose_gesture(&nose, true, true, 0) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, true, 999) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, true, 1000) == NOSE_LONG_PRESS);
}

static void lamp(void)
{
    toy_t toy;
    toy_init(&toy, 0);
    const toy_rgb_t red = {{255, 0, 0}}, blue = {{0, 0, 255}};
    assert(toy_lamp_set(&toy, LAMP_SOLID, red, 73, 1, 0));
    bsp_outputs_t out = toy_outputs(&toy, 300);
    assert(out.red == 255 && !out.blue && !out.green && out.brightness == 73);
    assert(!toy_update_standby(&toy, 310000, false));
    toy_feed_result(&toy, TOY_HAPPY, 311000);
    assert(toy_outputs(&toy, 330000).red == 255 && toy_outputs(&toy, 330000).green == 0);
    assert(toy_lamp_set(&toy, LAMP_SOLID, blue, 63, 2, 330000));
    out = toy_outputs(&toy, 330150);
    assert(out.red > 100 && out.blue > 100);
    assert(toy_start_nose_guide(&toy, 330400));
    assert(!toy_lamp_set(&toy, LAMP_SOLID, red, 70, 0, 330410));
    out = toy_outputs(&toy, 330500);
    assert(out.blue == 255 && !out.red);
    toy_stop(&toy, NULL, 330600, NULL);
    assert(!toy_outputs(&toy, 330901).brightness);
    assert(toy_lamp_set(&toy, LAMP_RAINBOW, red, 75, 1, 331000));
    assert(toy_outputs(&toy, 332500).green != toy_outputs(&toy, 335500).green);
    assert(toy_lamp_set(&toy, LAMP_AUTO, red, 75, 1, 336000));
    toy_feed_result(&toy, TOY_HAPPY, 337000);
    assert(toy_outputs(&toy, 347000).brightness == 20);
    assert(toy_outputs(&toy, 348000).brightness == 10);
    assert(!toy_outputs(&toy, 349000).brightness);
}

static void voice(void)
{
    toy_t toy;
    uint8_t previous = 0;
    for (unsigned sensitivity = 0; sensitivity <= 2; ++sensitivity) {
        toy_init(&toy, 0);
        assert(toy_lamp_set(&toy, LAMP_SOLID, (toy_rgb_t){{0,0,255}}, 58, sensitivity, 0));
        toy_set_recording(&toy, true, true, 400);
        assert(toy_outputs(&toy, 400).brightness == 10);
        for (unsigned i = 0; i < 60; ++i) toy_update_recording_light(&toy, 600);
        bsp_outputs_t out = toy_outputs(&toy, 1000);
        assert(out.blue == 255 && !out.red && out.brightness > previous && out.brightness <= 100);
        previous = out.brightness;
        for (unsigned i = 0; i < 140; ++i) toy_update_recording_light(&toy, 0);
        assert(toy_outputs(&toy, 2400).brightness == 10);
        toy_set_recording(&toy, false, false, 2410);
        assert(toy_outputs(&toy, 2560).brightness == 5);
        assert(!toy_outputs(&toy, 2800).brightness);
    }
}

int main(void)
{
    breathing();
    lamp();
    voice();
}
