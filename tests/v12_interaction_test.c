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

static void check_preferences(void)
{
    toy_t toy;
    toy_init(&toy, 0);
    toy.settings.preferences = (toy_preferences_t){37, 3, 0, 80, 2, 0, 3};
    assert(toy_preferences_valid(&toy.settings.preferences));
    assert(toy_outputs(&toy, 0).brightness == 37);
    assert(toy_start(&toy, 0));
    toy.settings.preferences.inhale_s = 30;
    const bsp_inputs_t quiet = {0};
    for (unsigned ms = 0; ms <= 7200; ms += 10) {
        assert(toy_step(&toy, &quiet, ms, NULL) == (ms == 7000));
        const bsp_outputs_t out = toy_outputs(&toy, ms);
        assert(out.motor == (ms - 4000 < 100 || ms - 7000 < 100));
        assert(out.brightness <= 80);
        if (ms == 2000 || ms == 7000) assert(out.brightness == 0);
        if (ms == 3000 || ms == 5500) assert(out.brightness == 40);
        if (ms == 4000) assert(toy.phase == TOY_EXHALE && out.brightness == 80);
    }
    toy_stop(&toy, &quiet, 7200, NULL);
    assert(toy_start(&toy, 7300));
    assert(toy.inhale_ms == 30000);
}

static void check_timed_guide(void)
{
    const uint32_t start = UINT32_MAX - 60000;
    const bsp_inputs_t quiet = {0};
    const struct {
        uint8_t in, hold, out, rounds;
        toy_guide_preset_t preset;
    } cases[] = {
        {4, 2, 6, 7, TOY_GUIDE_426},   // Stops at the hold / exhale boundary.
        {4, 0, 6, 9, TOY_GUIDE_46},    // Exactly aligned.
        {5, 1, 8, 6, TOY_GUIDE_CUSTOM},
        {2, 1, 4, 12, TOY_GUIDE_CUSTOM}, // Cuts the final exhale short.
        {1, 0, 1, 45, TOY_GUIDE_CUSTOM},
        {30, 30, 30, 1, TOY_GUIDE_CUSTOM},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        toy_t toy;
        toy_init(&toy, start);
        toy.settings.preferences = (toy_preferences_t){20, 5, 0, 80, cases[i].in, cases[i].hold, cases[i].out};
        assert(toy_start_nose_guide(&toy, start));
        unsigned count = 0;
        for (unsigned ms = 0; ms <= 92300; ms += 10) {
            const uint32_t now = start + ms;
            toy_breath_t result;
            if (toy_step(&toy, &quiet, now, &result)) {
                assert(result.preset == cases[i].preset);
                assert(result.completed_at == now && ms <= 92000);
                ++count;
            }
            const unsigned left = ms < 92000 ? 92000 - ms : 0;
            assert(toy_nose_seconds_left(&toy, now) == (ms < 2000 ? 90 : (left + 999) / 1000));
            assert(toy_remaining(&toy, now) <= left);
            assert((toy.phase == TOY_IDLE) == (left == 0));
            if (!left) assert(!toy_outputs(&toy, now).motor);
        }
        assert(count == cases[i].rounds && toy.count == count);
        assert(toy.guide_mode == GUIDE_CONTINUOUS);
    }

    // A stop arriving late must not count the unfinished thirteenth 2-1-4 cycle.
    toy_t toy;
    toy_init(&toy, start);
    toy.settings.preferences = (toy_preferences_t){20, 5, 0, 80, 2, 1, 4};
    assert(toy_start_nose_guide(&toy, start));
    for (unsigned ms = 0; ms < 92000; ms += 10) toy_step(&toy, &quiet, start + ms, NULL);
    assert(toy.phase == TOY_EXHALE && toy_remaining(&toy, start + 91990) == 10);
    assert(!toy_stop(&toy, &quiet, start + 93050, NULL) && toy.count == 12);
}

static void check_feedback_priority(void)
{
    const bsp_inputs_t quiet = {0};
    toy_t toy;
    toy_init(&toy, 0);
    for (unsigned i = 0; i < 14; ++i) {
        toy_emotion(&toy, i % 2 ? TOY_CALM : TOY_HAPPY, i * 10);
    }
    for (unsigned ms = 140; ms <= 900; ms += 10) {
        toy_step(&toy, &quiet, ms, NULL);
        assert(toy_outputs(&toy, ms).motor == (ms < 200 || (ms >= 280 && ms < 480)));
    }
    toy_emotion(&toy, TOY_HAPPY, 1000);
    toy_remind(&toy);
    toy_set_recording(&toy, true, false, 1050);
    toy_remind(&toy);
    assert(!toy_outputs(&toy, 1050).motor);
    toy_emotion(&toy, TOY_CALM, 1060);
    toy_set_recording(&toy, false, false, 1080); // canceled before the first frame
    for (unsigned ms = 1080; ms <= 1800; ms += 10) {
        toy_step(&toy, &quiet, ms, NULL);
        assert(!toy_outputs(&toy, ms).motor && !toy.reminder && !toy.remind_pending);
    }
    toy_remind(&toy);
    toy_step(&toy, &quiet, 2000, NULL);
    toy_step(&toy, &quiet, 4200, NULL);
    assert(toy_outputs(&toy, 4200).brightness == 0);
    toy_start(&toy, 4200);
    assert(toy_outputs(&toy, 4200).brightness == 20);
    toy_remind(&toy);
    toy_step(&toy, &quiet, 6200, NULL);
    toy_step(&toy, &quiet, 6330, NULL);
    toy_stop(&toy, &quiet, 6330, NULL);
    for (unsigned ms = 6330; ms <= 7000; ms += 10) {
        toy_step(&toy, &quiet, ms, NULL);
        assert(!toy_outputs(&toy, ms).motor);
        assert(!toy.reminder && !toy.remind_pending);
    }
}

static void check_guide(void)
{
    toy_t toy;
    const uint32_t start = UINT32_MAX - 5000;
    toy_init(&toy, start);
    assert(toy_start(&toy, start));
    unsigned rounds = 0, valid = 0;
    for (uint32_t ms = 0; ms <= 26360; ms += 10) {
        const uint32_t now = start + ms;
        const uint32_t sample = ms / 20;
        // A brief impulse during the first cue, then 500 ms of consecutive strong windows in round two.
        // The microphone timestamps the end of each completed 20 ms window.
        const bool blowing = (ms >= 8000 && ms < 8200) || (sample > 20400 / 20 && sample <= 20900 / 20);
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
        const uint32_t pulses[] = {6000, 8000, 14000, 18000, 20000, 26000};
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
            assert(output.brightness >= 20 && output.brightness <= 100);
            if (!t) assert(output.brightness == 20);
            if (t == 2000 || t == 9000) assert(output.brightness == 60);
            if (t >= 4000 && t <= 6000) assert(output.brightness == 100);
            if (t == 1000) assert(output.brightness == 33);
        }
        if (ms == 20890) assert(!toy.breath_valid);
        if (ms == 20900) assert(toy.breath_valid);
    }
    assert(rounds == 2 && valid == 1);
}

static void check_acoustic_windows(void)
{
    enum { CLEAN, QUIET_WINDOW, GAP, RESTART, MISSING, REPEAT, OTHER_PULSE, HIGH_BAND };
    const struct {
        unsigned delay, duration, fault;
        bool valid;
    } cases[] = {
        {0, 480, CLEAN, false}, {0, 500, CLEAN, true},
        {100, 480, CLEAN, false}, {100, 500, CLEAN, true},
        {240, 480, CLEAN, false}, {240, 500, CLEAN, true},
        {5500, 500, CLEAN, true}, {5520, 500, CLEAN, false},
        {0, 240, CLEAN, false}, {300, 40, CLEAN, false},
        {0, 500, QUIET_WINDOW, false}, {0, 500, GAP, false}, {0, 500, RESTART, false},
        {0, 500, MISSING, false}, {0, 500, REPEAT, false},
        {0, 500, OTHER_PULSE, false}, {0, 500, HIGH_BAND, false},
        {0, 800, GAP, true},
    };
    const uint32_t start = UINT32_MAX - 8250;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        toy_t toy;
        toy_init(&toy, start);
        toy_start(&toy, start);
        const unsigned onset = 8000 + cases[i].delay;
        const unsigned fault = cases[i].fault;
        toy_breath_t breath;
        for (unsigned ms = 0; ms <= 14000; ms += 10) {
            const unsigned end = ms / 20 * 20;
            const bool disrupted = end == 8300;
            const bool strong = end > onset && end <= onset + cases[i].duration &&
                                !(disrupted && fault == QUIET_WINDOW);
            const bsp_inputs_t input = {
                .airflow_unavailable = true, .mic_airflow_enabled = true,
                .mic_airflow_available = !(disrupted && fault == MISSING),
                .mic_airflow_sample_ms = start + end,
                .mic_airflow_sequence = UINT32_MAX - 411 + end / 20 + (end >= 8300 && fault == GAP) -
                                        (disrupted && fault == REPEAT),
                .mic_airflow_epoch = end >= 8300 && fault == RESTART,
                .mic_airflow_low = strong ? 140 : 10, .mic_airflow_total = fault == HIGH_BAND ? 500 : 160,
            };
            if (ms == 8300 && fault == OTHER_PULSE) toy.pending_mood_haptic = TOY_MOOD_HAPTIC_DEFERRED;
            assert(toy_step(&toy, &input, start + ms, &breath) == (ms == 14000));
            if (ms == 8300 && fault == OTHER_PULSE) assert(toy_outputs(&toy, start + ms).motor);
            if (ms < 8240) assert(!toy.mic_airflow_active);
            if (ms < onset + 500 || !cases[i].valid) assert(!toy.breath_valid);
            if (ms == onset + 500 && cases[i].valid && fault == CLEAN) assert(toy.breath_valid);
        }
        assert(breath.valid == cases[i].valid);
    }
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
    check_preferences();
    check_timed_guide();
    check_feedback_priority();
    check_guide();
    check_acoustic_windows();
    check_lights_and_reminder();
    check_white_recording_light();
    puts("V12 hold, release, 90 second guide, acoustic counts, reminder, recording light and wraparound passed");
    return 0;
}
