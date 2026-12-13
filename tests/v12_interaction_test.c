#include <assert.h>
#include <stdio.h>

#include "nose.h"
#include "toy.h"

static void check_tap_boundaries(void)
{
    const uint32_t start = UINT32_MAX - 300;
    nose_t nose = {0};
    assert(nose_gesture(&nose, true, true, start) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, true, start + 999) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, true, start + 1000) == NOSE_LONG_PRESS);
    nose.recording_held = true;
    assert(nose_set_mode(&nose, NOSE_RECORDING));
    assert(nose_gesture(&nose, false, true, 1800) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, false, 1900) == NOSE_RECORD_RELEASE);
    assert(nose_gesture(&nose, false, false, 1920) == NOSE_NO_GESTURE);
    assert(nose_set_mode(&nose, NOSE_IDLE));

    // A pair of taps toggles the guide twice and never records.
    assert(nose_gesture(&nose, true, true, 2000) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, false, 2060) == NOSE_SHORT_PRESS);
    assert(nose_set_mode(&nose, NOSE_GUIDING));
    assert(nose_gesture(&nose, true, true, 2140) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, false, 2200) == NOSE_SHORT_PRESS);
    assert(nose_set_mode(&nose, NOSE_IDLE));

    // Failed start, then an unrelated remote recording.
    assert(nose_gesture(&nose, true, true, 3000) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, true, 4000) == NOSE_LONG_PRESS);
    assert(nose_set_mode(&nose, NOSE_RECORDING));
    assert(nose_gesture(&nose, false, false, 4100) == NOSE_NO_GESTURE);
    assert(nose_set_mode(&nose, NOSE_IDLE));

    // Automatic stop while held must consume the release.
    assert(nose_gesture(&nose, true, true, 5000) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, true, 6000) == NOSE_LONG_PRESS);
    nose.recording_held = true;
    assert(nose_set_mode(&nose, NOSE_RECORDING));
    assert(nose_set_mode(&nose, NOSE_IDLE));
    assert(nose_gesture(&nose, false, false, 66000) == NOSE_NO_GESTURE);
}

static void check_guide(void)
{
    toy_t toy;
    const uint32_t start = UINT32_MAX - 5000;
    toy_init(&toy, start);
    assert(toy_start_nose_guide(&toy, start));
    unsigned rounds = 0, valid = 0;
    for (uint32_t ms = 0; ms <= 26360; ms += 10) {
        const uint32_t now = start + ms;
        const uint32_t sample = ms / 20;
        // A brief impulse during the first cue, then 500 ms of consecutive strong windows in round two.
        const bool blowing = (ms >= 8000 && ms < 8200) || (ms >= 20400 && ms < 20920);
        const bsp_inputs_t input = {
            .airflow_unavailable = true, .mic_airflow_enabled = true, .mic_airflow_available = true,
            .mic_airflow_sample_ms = start + sample * 20, .mic_airflow_sequence = sample,
            .mic_airflow_low = blowing ? 140 : 10, .mic_airflow_total = 160,
        };
        toy_breath_t breath;
        if (toy_step(&toy, &input, now, &breath)) {
            assert(ms == 14000 || ms == 26000);
            ++rounds;
            valid += breath.valid;
            assert(breath.count == rounds && breath.valid == (ms == 26000));
        }
        assert(!toy_update_standby(&toy, now, false));
        const bsp_outputs_t output = toy_outputs(&toy, now);
        const uint32_t pulses[] = {2000, 6000, 8000, 14000, 14180, 18000, 20000, 26000, 26180};
        bool motor = false;
        for (size_t i = 0; i < sizeof(pulses) / sizeof(*pulses); ++i) {
            motor |= ms - pulses[i] < 100;
        }
        assert(output.motor == motor);
        if (ms < 2000) {
            assert(toy.phase == TOY_CALIBRATE && output.brightness == 20);
        } else {
            const uint32_t t = (ms - 2000) % 12000;
            assert(toy.phase == (t < 4000 ? TOY_INHALE : t < 6000 ? TOY_HOLD : TOY_EXHALE));
            const uint8_t brightness = t < 4000 ? 20 + t * 80 / 4000 :
                                       t < 6000 ? 100 : 20 + (12000 - t) * 80 / 6000;
            assert(output.brightness == brightness);
        }
        if (ms == 20890) assert(!toy.breath_valid);
        if (ms == 20900) assert(toy.breath_valid);
    }
    assert(rounds == 2 && valid == 1);
}

static void check_lights_and_reminder(void)
{
    toy_t toy;
    const bsp_inputs_t quiet = {0};
    toy_init(&toy, 0);
    toy_emotion(&toy, TOY_HAPPY, 0);
    for (uint32_t ms = 0; ms <= 8000; ms += 10) {
        if (ms == 3000 || ms == 3300) toy_remind(&toy);
        assert(!toy_step(&toy, &quiet, ms, NULL));
        const bsp_outputs_t output = toy_outputs(&toy, ms);
        assert(output.motor == (ms < 200 || (ms >= 3000 && ms < 3200)));
        assert(output.brightness == (ms < 3000 || ms >= 7000 ? 20 : ms < 5000 ? 100 : 0));
        assert(toy.phase == TOY_IDLE && toy.reminder == (ms >= 3000 && ms < 7000));
        if (ms == 500) assert(output.red == 160);
        if (ms >= 1000) assert(output.red == 255 && output.green == 105 && output.blue == 166);
    }
    toy_start(&toy, 9000);
    toy_emotion(&toy, TOY_CALM, 9200);
    assert(!toy_step(&toy, &quiet, 10999, NULL));
    const bsp_outputs_t frozen = toy_outputs(&toy, 10999);
    assert(frozen.red == 255 && frozen.green == 105 && frozen.blue == 166 && !frozen.motor);
}

static void check_white_recording_light(void)
{
    toy_t toy;
    const uint32_t start = UINT32_MAX - 200;
    toy_init(&toy, start);
    toy_set_recording(&toy, true, true, start);
    for (uint32_t ms = 0; ms <= 60000; ms += 20) {
        const uint32_t now = start + ms;
        assert(!toy_update_standby(&toy, now, false));
        const bsp_outputs_t output = toy_outputs(&toy, now);
        assert(output.red == 255 && output.green == 255 && output.blue == 255 && output.halo == 100);
        const unsigned phase = ms % 2000;
        assert(output.brightness == 20 + (phase <= 1000 ? phase : 2000 - phase) * 40 / 1000);
    }
    toy_set_recording(&toy, false, false, start + 60000);
    const bsp_outputs_t idle = toy_outputs(&toy, start + 60000);
    assert(idle.red == 66 && idle.green == 216 && idle.blue == 121 && idle.brightness == 20);
}

int main(void)
{
    check_tap_boundaries();
    check_guide();
    check_lights_and_reminder();
    check_white_recording_light();
    puts("V12 hold-to-record and single taps, guide, acoustic counts, reminder, white recording light and wraparound passed");
    return 0;
}
