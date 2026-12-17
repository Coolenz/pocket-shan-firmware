#include <assert.h>
#include <stdio.h>

#include "bsp_light.h"
#include "nose.h"
#include "toy.h"

static void test_nose_gestures(void)
{
    nose_t nose = {0};
    assert(nose_gesture(&nose, true, true, 0) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, false, 999) == NOSE_SHORT_PRESS);
    assert(nose_gesture(&nose, false, false, 1000) == NOSE_NO_GESTURE);

    assert(nose_gesture(&nose, true, true, 1020) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, true, 2019) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, true, 2020) == NOSE_LONG_PRESS);
    assert(nose_gesture(&nose, false, true, 3020) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, false, 3040) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, true, false, 3060) == NOSE_SHORT_PRESS); // Simulated tap.
}

static void test_nose_hold_deadline(void)
{
    const uint32_t first = UINT32_MAX - 200;
    const nose_mode_t modes[] = {NOSE_IDLE, NOSE_GUIDING, NOSE_RECORDING};
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        const uint32_t deadline = modes[i] == NOSE_IDLE ? 1000 : 2000;
        for (uint32_t duration = deadline - 1; duration <= deadline + 1; ++duration) {
            nose_t nose = {.mode = modes[i]};
            assert(nose_gesture(&nose, true, true, first) == NOSE_NO_GESTURE);
            assert(nose_gesture(&nose, false, true, first + deadline - 20) == NOSE_NO_GESTURE);
            assert(nose_gesture(&nose, false, false, first + duration) ==
                   (modes[i] == NOSE_RECORDING ? NOSE_NO_GESTURE :
                    duration < deadline ? NOSE_SHORT_PRESS :
                    modes[i] == NOSE_IDLE ? NOSE_NO_GESTURE : NOSE_LONG_PRESS));
        }
    }
}

static void test_nose_mode_changes(void)
{
    nose_t nose = {0};
    assert(nose_set_mode(&nose, NOSE_GUIDING));
    assert(nose_gesture(&nose, true, true, 20) == NOSE_NO_GESTURE);
    assert(!nose_set_mode(&nose, NOSE_GUIDING));
    assert(nose_gesture(&nose, false, true, 1020) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, true, 2020) == NOSE_LONG_PRESS);
    assert(nose_set_mode(&nose, NOSE_IDLE));
    assert(nose_gesture(&nose, false, true, 3020) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, false, 3040) == NOSE_NO_GESTURE);

    assert(nose_set_mode(&nose, NOSE_RECORDING));
    assert(nose_gesture(&nose, true, true, 3060) == NOSE_NO_GESTURE);
    assert(nose_set_mode(&nose, NOSE_IDLE)); // Recording ended on its own.
    assert(nose_gesture(&nose, false, true, 4060) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, false, 4080) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, true, true, 4100) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, false, 4120) == NOSE_SHORT_PRESS);
}

static void test_breathing(void)
{
    toy_t toy;
    toy_breath_t report;
    unsigned reports = 0;
    toy_init(&toy, 0);
    toy_start(&toy, 0);
    toy_remind(&toy);
    for (uint32_t now = 20; now <= 122000; now += 20) {
        const bsp_inputs_t input = {
            .airflow_active = (now >= 9000 && now < 9600) || (now >= 21000 && now < 21400),
        };
        if (toy_step(&toy, &input, now, &report)) {
            ++reports;
            assert(report.count == reports);
            assert(report.valid == (reports == 1));
            assert(!report.peak_valid);
            assert(report.preset == TOY_GUIDE_426);
        }
        assert(toy.phase != TOY_IDLE);
        assert(!toy.reminder);
        if (now == 1980) {
            assert(toy.phase == TOY_CALIBRATE && !toy_outputs(&toy, now).motor);
        }
        if (now == 2000 || now == 6000 || now == 8000 || now == 14000 || now == 14180) {
            assert(toy_outputs(&toy, now).motor);
        }
        if (now == 2100 || now == 6100 || now == 8100 || now == 14100 || now == 14280) {
            assert(!toy_outputs(&toy, now).motor);
        }
    }
    assert(reports == 10 && toy.phase == TOY_INHALE);
    toy_stop(&toy, NULL, 122020, NULL);
    assert(toy.phase == TOY_IDLE && !toy_outputs(&toy, 122020).motor);
    const bsp_inputs_t quiet = {0};
    assert(!toy_step(&toy, &quiet, 122100, &report));
    assert(!toy.reminder && toy.remind_pending && toy_outputs(&toy, 122100).motor);
    assert(toy_outputs(&toy, 122100).brightness == 0);
    assert(!toy_step(&toy, &quiet, 122200, &report));
    assert(!toy_outputs(&toy, 122200).motor);
    assert(!toy_step(&toy, &quiet, 122280, &report) && toy_outputs(&toy, 122280).motor);
    assert(!toy_step(&toy, &quiet, 122380, &report) && !toy_outputs(&toy, 122380).motor);
    assert(!toy_step(&toy, &quiet, 122459, &report) && !toy.reminder);
    assert(!toy_step(&toy, &quiet, 122460, &report) && toy_outputs(&toy, 122460).motor);
    assert(toy.reminder && !toy.remind_pending && toy.reminder_at == 122460);
    assert(toy_outputs(&toy, 122460).brightness == 100);
}

static void test_stop_at_exhale_deadline(void)
{
    const uint32_t started_at = UINT32_MAX - 13000;
    const struct { uint32_t stop_after, flow_from, flow_until; bool complete, valid; } cases[] = {
        {13999, 9000, 9600, false, false},
        {14000, 9000, 9600, true, true},
        {14000, 13500, 13980, true, false},
        {14000, 13500, 14000, true, true},
        {14007, 13500, 14007, true, false},
        {14007, 9000, 9600, true, true},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        toy_t toy;
        toy_breath_t report = {.count = 99};
        toy_init(&toy, started_at);
        toy_start(&toy, started_at);
        for (uint32_t elapsed = 20; elapsed <= 13980; elapsed += 20) {
            const bsp_inputs_t input = {.airflow_active = elapsed >= cases[i].flow_from && elapsed <= cases[i].flow_until};
            assert(!toy_step(&toy, &input, started_at + elapsed, &report));
        }
        assert(toy.phase == TOY_EXHALE && toy.count == 0);
        const uint32_t stopped_at = started_at + cases[i].stop_after;
        const bsp_inputs_t terminal = {.airflow_active = cases[i].stop_after <= cases[i].flow_until};
        assert(toy_stop(&toy, &terminal, stopped_at, &report) == cases[i].complete);
        assert(toy.phase == TOY_IDLE && toy.count == (unsigned)cases[i].complete);
        assert(report.count == (cases[i].complete ? 1u : 99u));
        if (cases[i].complete) {
            assert(report.completed_at == started_at + 14000 && report.preset == TOY_GUIDE_426);
            assert(report.valid == cases[i].valid && !report.peak_valid);
        }
        assert(!toy_stop(&toy, &terminal, stopped_at, &report));
        const bsp_inputs_t late_flow = {.airflow_active = true};
        assert(!toy_step(&toy, &late_flow, stopped_at + 20, &report));
        assert(toy.count == (unsigned)cases[i].complete && report.count == (cases[i].complete ? 1u : 99u));
    }
}

static void test_timestamped_sample_when_stopping(void)
{
    const uint32_t started_at = UINT32_MAX - 13000;
    const struct { bool microphone; uint32_t sample_at, poll_at; bool valid; } cases[] = {
        {false, 14000, 14020, true},
        {false, 14020, 14020, false},
        {true, 14000, 14020, true},
        {true, 14020, 14020, false},
        {true, 14000, 14080, false},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        toy_t toy;
        toy_init(&toy, started_at);
        toy_start(&toy, started_at);
        const bool mic = cases[i].microphone;
        bsp_inputs_t input = { .airflow_unavailable = true, .pressure_available = !mic,
                               .mic_airflow_enabled = mic, .mic_airflow_available = mic, .mic_airflow_epoch = 1 };
        for (uint32_t elapsed = 20; elapsed < 14000; elapsed += 20) {
            const bool blowing = elapsed >= 13500;
            input.pressure_pa = blowing ? 35 : 5;
            input.pressure_sample_ms = started_at + elapsed;
            input.mic_airflow_sequence = elapsed / 20;
            input.mic_airflow_sample_ms = started_at + elapsed;
            input.mic_airflow_low = blowing ? 130 : 5;
            input.mic_airflow_total = blowing ? 160 : 10;
            assert(!toy_step(&toy, &input, started_at + elapsed, NULL));
        }
        assert(toy.phase == TOY_EXHALE && !toy.breath_valid);
        input.pressure_pa = 40;
        input.pressure_sample_ms = started_at + cases[i].sample_at;
        input.mic_airflow_sample_ms = input.pressure_sample_ms;
        input.mic_airflow_sequence = cases[i].sample_at / 20;
        const uint32_t poll_at = started_at + cases[i].poll_at;
        toy_t running = toy;
        toy_breath_t stopped, natural;
        assert(toy_step(&running, &input, poll_at, &natural));
        assert(toy_stop(&toy, &input, poll_at, &stopped));
        assert(stopped.count == 1 && stopped.completed_at == started_at + 14000);
        assert(stopped.valid == cases[i].valid && stopped.valid == natural.valid);
        assert(stopped.peak_valid == !mic && stopped.peak_valid == natural.peak_valid);
        if (!mic) {
            assert(stopped.peak == (cases[i].valid ? 35 : 30) && stopped.peak == natural.peak);
        }
        assert(toy.phase == TOY_IDLE && toy.haptic_count == 4);
    }
}

static void test_ninety_second_nose_guide(void)
{
    const uint32_t start = UINT32_MAX - 90000;
    const bsp_inputs_t quiet = {0};
    toy_t toy;
    toy_breath_t report;
    toy_init(&toy, start);
    assert(toy_start_nose_guide(&toy, start));
    unsigned reports = 0;
    for (uint32_t elapsed = 0; elapsed <= 92300; elapsed += 20) {
        const uint32_t now = start + elapsed;
        if (toy_step(&toy, &quiet, now, &report)) {
            ++reports;
            assert(report.count == reports && !report.valid);
            assert(elapsed == 2000 + 12000 * reports && report.completed_at == now);
        }
        if (elapsed < 92000) {
            assert(toy.phase != TOY_IDLE && toy.guide_mode == GUIDE_NOSE);
        } else {
            assert(toy.phase == TOY_IDLE && reports == 7 && toy.count == 7);
            const uint32_t stop_ms = elapsed - 92000;
            assert(toy_outputs(&toy, now).motor == (stop_ms < 100 || (stop_ms >= 180 && stop_ms < 280)));
        }
    }
    // A fresh press starts at zero. A manual stop cancels only that session.
    assert(toy_start_nose_guide(&toy, start + 93000) && toy.count == 0);
    assert(!toy_stop(&toy, &quiet, start + 94000, &report));
    assert(toy.phase == TOY_IDLE && toy.count == 0);
    assert(toy_start_preset(&toy, TOY_GUIDE_426, start + 305000));
    assert(!toy_start_nose_guide(&toy, start + 305020));
    for (uint32_t elapsed = 0; elapsed <= 302000; elapsed += 20) {
        toy_step(&toy, &quiet, start + 305000 + elapsed, &report);
    }
    assert(toy.count == 25 && toy.phase == TOY_INHALE);
}

static void test_breath_count_beyond_legacy_limit(void)
{
    toy_t toy;
    toy_breath_t report;
    const bsp_inputs_t quiet = {0};
    toy_init(&toy, 0);
    assert(toy_start_preset(&toy, TOY_GUIDE_46, 0));
    assert(!toy_step(&toy, &quiet, 2000, &report));
    for (uint32_t count = 1; count <= 260; ++count) {
        const uint32_t cycle = (count - 1) * 10000;
        assert(!toy_step(&toy, &quiet, 6000 + cycle, &report));
        assert(toy_step(&toy, &quiet, 12000 + cycle, &report));
        assert(report.count == count && toy.count == count);
    }
    toy_stop(&toy, NULL, 2603000, NULL);
    assert(toy_start_preset(&toy, TOY_GUIDE_426, 2603020));
    assert(toy.count == 0);
}

static void test_long_exhale_guide(void)
{
    toy_t toy;
    toy_breath_t report;
    toy_init(&toy, 0);
    assert(!toy_start_preset(&toy, TOY_GUIDE_COUNT, 0));
    assert(!toy_start_preset(&toy, (toy_guide_preset_t)255, 0));
    assert(toy.phase == TOY_IDLE);
    assert(toy_start_preset(&toy, TOY_GUIDE_46, 0));
    assert(toy_remaining(&toy, 0) == 2000);

    for (uint32_t now = 20; now <= 22000; now += 20) {
        const bsp_inputs_t input = { .airflow_active = now >= 6200 && now <= 6800 };
        assert(toy_step(&toy, &input, now, &report) == (now == 12000 || now == 22000));
        assert(toy.phase != TOY_HOLD && toy.phase != TOY_REST);
        if (now == 2000 || now == 12000 || now == 22000) {
            assert(toy.phase == TOY_INHALE && toy_remaining(&toy, now) == 4000);
        } else if (now == 6000 || now == 16000) {
            assert(toy.phase == TOY_EXHALE && toy_remaining(&toy, now) == 6000);
            assert(toy_outputs(&toy, now).motor);
        } else if (now == 6180) {
            assert(!toy_outputs(&toy, now).motor);
            assert(!toy_start_preset(&toy, TOY_GUIDE_BOX, now));
            toy_start(&toy, now);
            assert(toy.guide_preset == TOY_GUIDE_46 && toy.phase_at == 6000);
        } else if (now == 9000) {
            assert(toy_outputs(&toy, now).brightness == 50);
        }
        if (now == 12000 || now == 22000) {
            assert(report.count == (now == 12000 ? 1 : 2));
            assert(report.valid == (now == 12000) && !report.peak_valid);
            assert(report.preset == TOY_GUIDE_46);
        }
    }
}

static void test_box_guide(void)
{
    toy_t toy;
    toy_breath_t report;
    toy_init(&toy, 0);
    assert(toy_start_preset(&toy, TOY_GUIDE_BOX, 0));

    for (uint32_t now = 20; now <= 30000; now += 20) {
        const bool blow = now >= 10240 && now <= 10840;
        const bool rest_noise = now > 14000 && now <= 18000;
        const bsp_inputs_t input = {
            .pressure_available = true,
            .pressure_pa = rest_noise ? 170 : blow ? 100 : 70,
            .pressure_sample_ms = now,
        };
        assert(toy_step(&toy, &input, now, &report) == (now == 14000 || now == 30000));
        if (now == 2000 || now == 18000) {
            assert(toy.phase == TOY_INHALE && toy_remaining(&toy, now) == 4000);
            assert(toy_outputs(&toy, now).motor);
        } else if (now == 6000 || now == 22000) {
            assert(toy.phase == TOY_HOLD && toy_remaining(&toy, now) == 4000);
            assert(toy_outputs(&toy, now).brightness == 100 && toy_outputs(&toy, now).motor);
        } else if (now == 10000 || now == 26000) {
            assert(toy.phase == TOY_EXHALE && toy_remaining(&toy, now) == 4000);
            assert(toy_outputs(&toy, now).motor);
        } else if (now == 12000) {
            assert(toy_outputs(&toy, now).brightness == 50);
        } else if (now == 14000 || now == 30000) {
            assert(toy.phase == TOY_REST && toy_remaining(&toy, now) == 4000);
            assert(toy_outputs(&toy, now).brightness == 0 && toy_outputs(&toy, now).motor);
            assert(report.count == (now == 14000 ? 1 : 2));
            assert(report.valid == (now == 14000) && report.peak_valid && report.peak == (now == 14000 ? 30 : 0));
            assert(report.preset == TOY_GUIDE_BOX);
        } else if (now == 14180 || now == 17980) {
            assert(toy.phase == TOY_REST && toy.flow_source == TOY_FLOW_NONE && toy.peak == 30);
            assert(toy_outputs(&toy, now).brightness == 0 && !toy_outputs(&toy, now).motor);
            assert(!toy_update_standby(&toy, now, false));
        }
    }
    toy_stop(&toy, NULL, 30020, NULL);
    assert(toy.phase == TOY_IDLE && toy_remaining(&toy, 30020) == 0 && !toy_outputs(&toy, 30020).motor);
    toy_set_recording(&toy, true, true, 30400);
    assert(!toy_start_preset(&toy, TOY_GUIDE_BOX, 30420));
    toy_set_recording(&toy, false, false, 30440);
    toy_start(&toy, 30460);
    assert(toy.phase == TOY_CALIBRATE && toy.guide_preset == TOY_GUIDE_426 && toy.count == 0);
}

static void test_belly_light_follows_offline_guide(void)
{
    enum { PIXELS = 12 };
    const bsp_inputs_t quiet = {0};
    const struct {
        uint32_t at;
        toy_phase_t phase;
        toy_ws2812_pixel_t center;
    } frames[] = {
        {    0, TOY_CALIBRATE, {  0,   0,   0}},
        { 2000, TOY_INHALE,    {  0,   0,   0}},
        { 4000, TOY_INHALE,    { 33, 108,  61}},
        { 6000, TOY_HOLD,      { 66, 216, 121}},
        { 7000, TOY_HOLD,      {255, 105, 166}},
        { 8000, TOY_EXHALE,    {255, 105, 166}},
        {11000, TOY_EXHALE,    {128,  53,  83}},
        {14000, TOY_INHALE,    {  0,   0,   0}},
    };

    toy_t toy;
    toy_breath_t breath;
    toy_ws2812_pixel_t pixels[PIXELS];
    toy_init(&toy, 0);
    toy_start(&toy, 0);
    for (size_t i = 0; i < sizeof(frames) / sizeof(frames[0]); ++i) {
        uint32_t now = frames[i].at;
        bool reported = toy_step(&toy, &quiet, now, &breath);
        assert(reported == (now == 14000));
        assert(toy.phase == frames[i].phase);

        const bsp_outputs_t output = toy_outputs(&toy, now);
        bsp_light_render(&output, BSP_LIGHT_RING, 0, PIXELS, pixels);
        const toy_ws2812_pixel_t center = frames[i].center;
        for (unsigned pixel = 0; pixel < PIXELS; pixel += PIXELS / 2) {
            assert(pixels[pixel].red == center.red);
            assert(pixels[pixel].green == center.green);
            assert(pixels[pixel].blue == center.blue);
        }
        assert(pixels[3].red == 0 && pixels[3].green == 0 && pixels[3].blue == 0);
        if (now == 6000) {
            toy_emotion(&toy, TOY_HAPPY, now);
        }
    }
    assert(breath.count == 1 && !breath.valid);

    nose_t nose = {0};
    nose_set_mode(&nose, NOSE_GUIDING);
    assert(nose_gesture(&nose, true, true, 14100) == NOSE_NO_GESTURE);
    assert(nose_gesture(&nose, false, true, 16100) == NOSE_LONG_PRESS);
    assert(!toy_stop(&toy, &quiet, 16100, NULL));
    const bsp_outputs_t stopped = toy_outputs(&toy, 16100);
    assert(toy.phase == TOY_IDLE && stopped.brightness == 0);
    bsp_light_render(&stopped, BSP_LIGHT_RING, 0, PIXELS, pixels);
    for (unsigned pixel = 0; pixel < PIXELS; ++pixel) {
        assert(pixels[pixel].red == 0 && pixels[pixel].green == 0 && pixels[pixel].blue == 0);
    }
    assert(toy_outputs(&toy, 17100).brightness == 0);
}

static void test_calibrated_pressure(void)
{
    toy_t toy;
    toy_breath_t report;
    const struct { uint32_t at; bool valid; int16_t peak; } expected[] = {
        {14000, false, 20}, {26000, true, 42}, {38000, false, 35}, {50000, true, -17},
    };
    unsigned reports = 0;
    bsp_inputs_t input = { .pressure_available = true, .pressure_pa = 80 };
    toy_init(&toy, 0);
    assert(!toy_step(&toy, &input, 0, &report));
    assert(!toy.pressure_valid && !toy.peak_valid);
    toy_start(&toy, 0);

    for (uint32_t now = 20; now <= 50000; now += 20) {
        input = (bsp_inputs_t){ .pressure_sample_ms = now };
        if (now == 20 || now == 40 || now == 2000) {
            input.pressure_available = true;
            input.pressure_pa = now == 20 ? 50 : now == 40 ? 70 : 65;
        } else if (now >= 8000 && now <= 14000) {
            input.pressure_available = true;
            input.pressure_pa = 80;
            input.airflow_active = true;
        } else if (now >= 20100 && now <= 21100) {
            input.pressure_available = true;
            input.pressure_pa = now == 21000 ? 102 : 81;
        } else if (now >= 32100 && now < 33000) {
            input.pressure_available = now < 32400 || now >= 32700;
            input.pressure_pa = 95;
            input.airflow_active = true;
        } else if (now >= 44100 && now <= 44800) {
            input.pressure_available = now <= 44120;
            input.pressure_pa = now == 44100 ? INT16_MIN : 43;
            input.airflow_active = true;
        }

        if (toy_step(&toy, &input, now, &report)) {
            assert(reports < sizeof(expected) / sizeof(expected[0]));
            assert(now == expected[reports].at && report.count == reports + 1);
            assert(report.peak_valid);
            assert(report.valid == expected[reports].valid && report.peak == expected[reports].peak);
            if (now == 26000 || now == 50000) {
                assert(!toy.pressure_valid);
            }
            ++reports;
        }

        if (now < 2000) {
            assert(!toy.pressure_valid && !toy.peak_valid);
        } else if (now == 2000) {
            assert(toy.pressure_valid && toy.pressure == 5);
        } else if (now == 20580 || now == 20600) {
            assert(toy.breath_valid == (now == 20600));
        } else if (now == 44100) {
            assert(toy.pressure_valid && toy.pressure == INT16_MIN + 1);
        }
    }

    assert(reports == sizeof(expected) / sizeof(expected[0]));
    toy_stop(&toy, NULL, 50020, NULL);
    assert(!toy.pressure_valid && !toy.peak_valid);
}

static void test_pressure_without_baseline(void)
{
    toy_t toy;
    toy_breath_t report;
    unsigned reports = 0;
    toy_init(&toy, 0);
    toy_start(&toy, 0);

    for (uint32_t now = 20; now <= 26000; now += 20) {
        const bsp_inputs_t input = {
            .pressure_available = now >= 2000 && (now < 20300 || now > 20500),
            .pressure_pa = now < 20000 ? 100 : -10,
            .pressure_sample_ms = now,
            .airflow_active = now >= 20100 && now <= 20700,
        };
        if (toy_step(&toy, &input, now, &report)) {
            assert(now == 14000 + 12000 * reports);
            ++reports;
            assert(!report.peak_valid);
            assert(report.valid == (now == 26000));
        }
        assert(!toy.pressure_valid && !toy.peak_valid);
    }
    assert(reports == 2);
}

static void test_timestamped_calibration(void)
{
    const uint32_t start = UINT32_MAX - 79;
    const struct { uint32_t polled_after; int32_t sampled_after; int16_t pressure; } readings[] = {
        {20, -10, 250},
        {100, 80, 30},
        {120, 80, 30},
        {140, 80, 30},
        {160, 160, 70},
        {180, 180, BSP_PRESSURE_UNAVAILABLE},
        {2000, 1999, 80},
        {2020, 2000, 250},
    };
    toy_t toy;
    toy_breath_t report;
    toy_init(&toy, start);
    toy_start(&toy, start);

    for (size_t i = 0; i < sizeof(readings) / sizeof(readings[0]); ++i) {
        const bsp_inputs_t input = {
            .pressure_available = true,
            .pressure_pa = readings[i].pressure,
            .pressure_sample_ms = start + readings[i].sampled_after,
        };
        assert(!toy_step(&toy, &input, start + readings[i].polled_after, &report));
        if (readings[i].polled_after < 2000) {
            assert(toy.phase == TOY_CALIBRATE && !toy.pressure_valid);
        }
    }
    assert(toy.phase == TOY_INHALE);
    assert(toy.calibration_count == 3 && toy.baseline == 60);
}

static void test_timestamped_exhale(void)
{
    const uint32_t start = UINT32_MAX - 8279;
    toy_t toy;
    toy_breath_t report;
    toy_init(&toy, start);
    toy_start(&toy, start);

    for (uint32_t elapsed = 20; elapsed <= 13980; elapsed += 20) {
        // Two measured samples can be 80 ms apart across a 100 ms application poll gap.
        if (elapsed > 13500 && elapsed < 13600) continue;
        bsp_inputs_t input = { .pressure_available = true, .pressure_sample_ms = start + elapsed };
        if (elapsed < 2000) {
            input.pressure_pa = 50;
        } else if (elapsed == 8000 || elapsed == 8020) {
            input.pressure_pa = 250;
            input.pressure_sample_ms = start + 7980;
            input.airflow_active = true;
        } else if (elapsed == 8040) {
            input.pressure_pa = 70;
        } else if (elapsed >= 8100 && elapsed <= 8660) {
            input.pressure_pa = 81;
            input.pressure_sample_ms = start + (elapsed < 8160 ? 8100 : 8160);
        } else if (elapsed >= 8680 && elapsed <= 9160) {
            input.pressure_pa = 81;
        } else if (elapsed >= 13500) {
            input.pressure_pa = 81;
            // The same pressure is polled four times before the next completed hardware sample.
            input.pressure_sample_ms = start + 13500 + ((elapsed - 13500) / 80) * 80;
        } else {
            input.pressure_available = false;
        }
        assert(!toy_step(&toy, &input, start + elapsed, &report));
        assert(!toy.breath_valid);
        if (elapsed == 8020) {
            assert(toy.flow_source == TOY_FLOW_DIGITAL && !toy.peak_valid);
        } else if (elapsed == 8040) {
            assert(toy.flow_source == TOY_FLOW_PRESSURE && !toy.flow_active);
            assert(toy.peak_valid && toy.peak == 20);
        } else if (elapsed == 8680) {
            assert(toy.flow_at == start + 8680);
        }
    }

    // The last sample completes on time, although the application observes it after exhale ends.
    const bsp_inputs_t last = {
        .pressure_available = true, .pressure_pa = 95, .pressure_sample_ms = start + 14000,
    };
    assert(toy_step(&toy, &last, start + 14020, &report));
    assert(report.valid && report.peak_valid && report.peak == 45);
}

static void test_first_exhale_pressure_sample(void)
{
    const uint32_t start = UINT32_MAX - 6010;
    const struct { toy_guide_preset_t preset; uint32_t exhale_at, duration; } guides[] = {
        {TOY_GUIDE_426, 8000, 6000}, {TOY_GUIDE_46, 6000, 6000}, {TOY_GUIDE_BOX, 10000, 4000},
    };
    for (size_t i = 0; i < sizeof(guides) / sizeof(guides[0]); ++i) {
        toy_t toy;
        toy_breath_t report;
        bsp_inputs_t input = { .pressure_available = true, .pressure_pa = 50, .pressure_sample_ms = start + 20 };
        toy_init(&toy, start);
        assert(toy_start_preset(&toy, guides[i].preset, start));
        assert(!toy_step(&toy, &input, start + 20, &report));
        assert(!toy_step(&toy, &input, start + 2000, &report));
        if (guides[i].exhale_at > 6000) {
            assert(!toy_step(&toy, &input, start + 6000, &report));
        }

        const uint32_t exhale_at = start + guides[i].exhale_at;
        // The first completed sample appears on the poll that also advances the phase.
        input.pressure_pa = 95;
        input.pressure_sample_ms = exhale_at + 5;
        assert(!toy_step(&toy, &input, exhale_at + 20, &report));
        assert(toy.phase == TOY_EXHALE && toy.flow_at == exhale_at + 5);
        for (uint32_t offset = 25; offset <= 505; offset += 20) {
            input.pressure_pa = 75;
            input.pressure_sample_ms = exhale_at + offset;
            assert(!toy_step(&toy, &input, exhale_at + offset + 15, &report));
        }
        input.pressure_available = false;
        assert(toy_step(&toy, &input, exhale_at + guides[i].duration, &report));
        assert(report.valid && report.peak_valid && report.peak == 45);
    }
}

static void test_digital_airflow_at_exhale_edges(void)
{
    const struct { uint32_t poll_shift; bool exact_first; } cases[] = {
        {0, true}, {7, false}, {7, true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const uint32_t start = UINT32_MAX - 13000;
        const uint32_t shift = cases[i].poll_shift;
        const uint32_t first = 8000 + shift;
        const uint32_t last = first + (cases[i].exact_first ? 500 : 499);
        const uint32_t second = 25500 + shift;
        toy_t toy;
        toy_breath_t report;
        toy_init(&toy, start);
        toy_start(&toy, start);

        for (uint32_t elapsed = 20 + shift; elapsed <= 26000 + shift; elapsed += 20) {
            const bsp_inputs_t input = {
                .airflow_active = (elapsed >= 8000 && elapsed <= last) || elapsed >= second,
            };
            const bool first_report = elapsed == 14000 + shift;
            const bool second_report = elapsed == 26000 + shift;
            assert(toy_step(&toy, &input, start + elapsed, &report) == (first_report || second_report));
            if (elapsed == first) {
                assert(toy.flow_active && toy.flow_source == TOY_FLOW_DIGITAL && toy.flow_at == start + first);
            }
            if (!cases[i].exact_first && elapsed == first + 480) {
                assert(!toy_step(&toy, &input, start + last, &report) && !toy.breath_valid);
            }
            if (first_report) {
                assert(report.count == 1 && report.valid == cases[i].exact_first && !report.peak_valid);
            }
            if (second_report) {
                // The shifted poll reaches 500 ms only after the exhale window closed.
                assert(report.count == 2 && report.valid == (shift == 0) && !report.peak_valid);
            }
        }
    }
}

static void test_digital_airflow_counts_once_until_release(void)
{
    const uint32_t start = UINT32_MAX - 13000;
    toy_t toy;
    toy_breath_t report;
    toy_init(&toy, start);
    toy_start(&toy, start);

    for (uint32_t elapsed = 20; elapsed <= 38000; elapsed += 20) {
        if (elapsed >= 25000 && elapsed < 25160) {
            continue;
        }
        const bool unavailable = elapsed >= 14800 && elapsed < 15000;
        const bool active = (elapsed >= 7800 && elapsed < 28000) || elapsed >= 31960;
        const bsp_inputs_t input = {.airflow_active = active && !unavailable, .airflow_unavailable = unavailable};
        const bool reported = toy_step(&toy, &input, start + elapsed, &report);
        assert(reported == (elapsed == 14000 || elapsed == 26000 || elapsed == 38000));
        if (reported) {
            assert(report.count == (elapsed - 2000) / 12000);
            assert(report.completed_at == start + elapsed && !report.peak_valid);
            // An unavailable reading and a skipped poll are not releases; the third interval has a real release.
            assert(report.valid == (elapsed != 26000));
        }
    }
}

static void test_digital_airflow_active_at_guide_start(void)
{
    toy_t toy;
    toy_breath_t report;
    toy_init(&toy, 0);
    const bsp_inputs_t quiet = {0};
    assert(!toy_step(&toy, &quiet, 0, &report));
    toy_start(&toy, 20);

    for (uint32_t elapsed = 0; elapsed <= 38000; elapsed += 20) {
        const bool unavailable = elapsed >= 15000 && elapsed < 15200;
        const bool active = elapsed < 28000 || elapsed >= 31960;
        const bsp_inputs_t input = {.airflow_active = active && !unavailable, .airflow_unavailable = unavailable};
        const bool reported = toy_step(&toy, &input, 20 + elapsed, &report);
        assert(reported == (elapsed == 14000 || elapsed == 26000 || elapsed == 38000));
        if (reported) {
            assert(report.valid == (elapsed == 38000));
        }
    }
}

static void test_digital_airflow_requires_observed_duration(void)
{
    toy_t toy;
    toy_breath_t report;
    toy_init(&toy, 0);
    toy_start(&toy, 0);

    for (uint32_t now = 20; now <= 26000; now += 20) {
        if (now >= 13700 && now < 13800) {
            continue;
        }
        const bsp_inputs_t input = {.airflow_active = now >= 13500};
        const bool reported = toy_step(&toy, &input, now, &report);
        assert(reported == (now == 14000 || now == 26000));
        if (reported) {
            // The missing samples prevent the first qualification. The next window observes a full interval.
            assert(report.valid == (now == 26000));
        }
    }
}

static void test_microphone_breathing(void)
{
    toy_t toy;
    toy_breath_t report;
    bsp_inputs_t input = { .airflow_unavailable = true, .mic_airflow_enabled = true,
                           .mic_airflow_available = true };
    toy_init(&toy, 0);
    toy_start(&toy, 0);

    for (uint32_t now = 20; now <= 14000; now += 20) {
        ++input.mic_airflow_sequence;
        input.mic_airflow_sample_ms = now;
        input.mic_airflow_low = 30;
        input.mic_airflow_total = 40;
        if (now >= 8000 && now < 8240) {
            input.mic_airflow_low = 180;
            input.mic_airflow_total = 240;
        } else if (now >= 8240 && now < 8800) {
            input.mic_airflow_low = 100;
            input.mic_airflow_total = 120;
        } else if (now >= 8800 && now < 9400) {
            input.mic_airflow_low = 180;
            input.mic_airflow_total = 700;
        } else if (now >= 9400 && now <= 9900) {
            input.mic_airflow_low = 180;
            input.mic_airflow_total = 240;
        }

        assert(toy_step(&toy, &input, now, &report) == (now == 14000));
        assert(!toy.pressure_valid && !toy.peak_valid);
        if (now == 2000) {
            assert(toy.mic_airflow_calibrated && toy.mic_airflow_threshold == 114);
        }
        if (now < 8240 || now == 14000) {
            assert(toy.flow_source == TOY_FLOW_NONE);
        } else {
            assert(toy.flow_source == TOY_FLOW_MIC);
        }
        assert(toy.mic_airflow_active == (now >= 9400 && now <= 9900));
        assert(toy.breath_valid == (now >= 9900));
    }
    assert(report.valid && !report.peak_valid);
}

static void test_microphone_freshness(void)
{
    for (unsigned run = 0; run < 2; ++run) {
        toy_t toy;
        toy_breath_t report;
        bsp_inputs_t input = { .airflow_unavailable = true, .mic_airflow_enabled = true,
                               .mic_airflow_available = true };
        toy_init(&toy, 0);
        toy_start(&toy, 0);

        for (uint32_t now = 20; now <= 14000; now += 20) {
            if (now <= (run ? 400 : 380) || now == 8240 || now == 9300) {
                ++input.mic_airflow_sequence;
                input.mic_airflow_sample_ms = now;
            }
            input.mic_airflow_low = now < 8240 ? 10 : 180;
            input.mic_airflow_total = now < 8240 ? 16 : 200;
            input.mic_airflow_available = now != 9320;

            assert(toy_step(&toy, &input, now, &report) == (now == 14000));
            if (now == 2000) {
                assert(toy.mic_airflow_calibrated == (run == 1));
                assert(toy.mic_airflow_threshold == (run ? 80 : 0));
            }
            if (now == 8240 || now == 8300 || now == 9300) {
                assert(toy.mic_airflow_active == (run == 1));
            }
            if (now == 8320 || now == 9320 || now == 9380) {
                assert(toy.flow_source == TOY_FLOW_NONE && !toy.mic_airflow_active);
            }
        }
        assert(!report.valid && !report.peak_valid);
    }
}

static void test_microphone_duration_at_window_end(void)
{
    const struct { uint32_t end; bool stream_reset, sequence_gap, delayed_window, valid; } cases[] = {
        { .end = 460 }, { .end = 499 }, { .end = 500, .valid = true },
        { .end = 500, .stream_reset = true }, { .end = 500, .sequence_gap = true },
        { .end = 500, .delayed_window = true },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const uint32_t start = UINT32_MAX - 8600;
        toy_t toy;
        toy_breath_t report;
        bsp_inputs_t input = { .airflow_unavailable = true, .mic_airflow_enabled = true,
                               .mic_airflow_available = true, .mic_airflow_sequence = UINT32_MAX - 410,
                               .mic_airflow_epoch = UINT32_MAX, .mic_airflow_low = 10, .mic_airflow_total = 16 };
        toy_init(&toy, start);
        toy_start(&toy, start);
        for (uint32_t elapsed = 20; elapsed <= 8000; elapsed += 20) {
            ++input.mic_airflow_sequence;
            input.mic_airflow_sample_ms = start + elapsed;
            assert(!toy_step(&toy, &input, start + elapsed, &report));
        }
        assert(toy.phase == TOY_EXHALE && toy.mic_airflow_calibrated);

        const uint32_t first = start + 8240;
        input.mic_airflow_low = 180;
        input.mic_airflow_total = 240;
        ++input.mic_airflow_sequence;
        input.mic_airflow_sample_ms = first - 20;
        assert(!toy_step(&toy, &input, first, &report));
        assert(toy.flow_source == TOY_FLOW_NONE);

        for (uint32_t offset = 0; offset <= 460; offset += 20) {
            ++input.mic_airflow_sequence;
            input.mic_airflow_sample_ms = first + offset;
            assert(!toy_step(&toy, &input, first + offset + 7, &report));
            assert(!toy.breath_valid && toy.flow_source == TOY_FLOW_MIC && toy.flow_at == first);
        }
        if (cases[i].end > 460 && !cases[i].delayed_window) {
            ++input.mic_airflow_sequence;
            input.mic_airflow_sample_ms = first + 480;
            if (cases[i].stream_reset) ++input.mic_airflow_epoch;
            if (cases[i].sequence_gap) ++input.mic_airflow_sequence;
            assert(!toy_step(&toy, &input, first + 482, &report));
        }
        if (cases[i].end > 460) {
            ++input.mic_airflow_sequence;
            input.mic_airflow_sample_ms = first + cases[i].end;
        }
        assert(!toy_step(&toy, &input, first + 500, &report));
        assert(toy.breath_valid == cases[i].valid);
        assert(!toy_step(&toy, &input, first + 520, &report));
        assert(toy.breath_valid == cases[i].valid);
        assert(!toy_step(&toy, &input, first + cases[i].end + 61, &report));
        assert(toy.flow_source == TOY_FLOW_NONE && !toy.mic_airflow_active);
        assert(toy_step(&toy, &input, start + 14000, &report));
        assert(report.valid == cases[i].valid);
    }
}

static void test_breath_source_changes(void)
{
    toy_t toy;
    toy_breath_t report;
    toy_init(&toy, 0);
    toy_start(&toy, 0);

    for (uint32_t now = 20; now <= 14000; now += 20) {
        const bool digital = now >= 8500 && now < 8800;
        const bool pressure = now >= 8800 && now < 9200;
        const bool mic_blowing = now >= 8240 && now < 9760;
        const bsp_inputs_t input = {
            .pressure_available = now <= 2000 || pressure,
            .pressure_pa = pressure ? 105 : 70,
            .pressure_sample_ms = now,
            .airflow_unavailable = now > 2000 && !digital && !pressure,
            .airflow_active = digital || pressure,
            .mic_airflow_enabled = true,
            .mic_airflow_available = true,
            .mic_airflow_sequence = now / 20,
            .mic_airflow_sample_ms = now,
            .mic_airflow_low = mic_blowing ? 180 : 10,
            .mic_airflow_total = mic_blowing ? 220 : 16,
        };
        if (now == 9420) {
            toy_emotion(&toy, TOY_HAPPY, now);
        }

        assert(toy_step(&toy, &input, now, &report) == (now == 14000));
        assert(!toy.breath_valid);
        if (now == 8240 || now == 9200 || now == 9700) {
            assert(toy.flow_source == TOY_FLOW_MIC && toy.flow_at == now);
        } else if (now == 8500) {
            assert(toy.flow_source == TOY_FLOW_DIGITAL && toy.flow_at == now && !toy.mic_airflow_active);
        } else if (now == 8800) {
            assert(toy.flow_source == TOY_FLOW_PRESSURE && toy.flow_at == now && !toy.mic_airflow_active);
        } else if (now == 9420 || now == 9680) {
            assert(toy.flow_source == TOY_FLOW_NONE && !toy.mic_airflow_active);
        }
    }
    assert(!report.valid && report.peak_valid && report.peak == 35);
}

static void test_recording_feedback(void)
{
    toy_t toy;
    toy_breath_t report;
    const bsp_inputs_t quiet = {0};
    toy_init(&toy, 0);
    toy_feed_wait(&toy, true, 0);
    toy_set_recording(&toy, true, false, 10);
    assert(toy.recording && !toy.capturing && !toy.feed_waiting);
    assert(toy_outputs(&toy, 10).halo == 30 && !toy_outputs(&toy, 10).motor);
    toy_start(&toy, 12);
    assert(toy.phase == TOY_IDLE);
    toy_set_recording(&toy, false, false, 15);
    assert(!toy.recording && !toy_outputs(&toy, 15).motor);

    toy_set_recording(&toy, true, false, 18);
    toy_set_recording(&toy, true, true, 20);
    assert(toy.recording && toy.capturing);
    toy_start(&toy, 40);
    assert(toy.phase == TOY_IDLE);
    bsp_outputs_t output = toy_outputs(&toy, 20);
    assert(output.red == 66 && output.green == 216 && output.blue == 121 && output.motor);
    assert(output.halo == 100 && output.brightness == 0);
    toy_remind(&toy);
    assert(!toy_step(&toy, &quiet, 1040, &report) && !toy.reminder);
    toy_set_recording(&toy, true, false, 1060);
    output = toy_outputs(&toy, 1060);
    assert(output.halo == 30 && output.motor);
    toy_start(&toy, 1070);
    assert(toy.phase == TOY_IDLE);
    assert(!toy_step(&toy, &quiet, 1075, &report) && !toy.reminder);
    toy_set_recording(&toy, false, false, 1080);
    assert(!toy_step(&toy, &quiet, 1080, &report) && !toy.reminder && toy.remind_pending);
    assert(!toy_step(&toy, &quiet, 1419, &report) && !toy.reminder);
    assert(!toy_step(&toy, &quiet, 1420, &report) && toy.reminder);
    assert(toy_outputs(&toy, 1420).brightness == 100 && toy_outputs(&toy, 1420).motor);
}

static void test_recording_feedback_for_short_capture(void)
{
    toy_t toy;
    const bsp_inputs_t quiet = {0};
    const uint32_t start = UINT32_MAX - 10;
    toy_init(&toy, start);
    toy_set_recording(&toy, true, true, start);
    assert(toy_outputs(&toy, start).motor);

    toy_set_recording(&toy, true, false, start + 20);
    assert(toy_outputs(&toy, start + 20).halo == 30);
    for (uint32_t elapsed = 20; elapsed <= 580; elapsed += 20) {
        const uint32_t now = start + elapsed;
        toy_set_recording(&toy, elapsed < 40, false, now);
        assert(!toy_step(&toy, &quiet, now, NULL));
        const bool expected = elapsed < 100 || (elapsed >= 180 && elapsed < 280) ||
                              (elapsed >= 360 && elapsed < 460);
        assert(toy_outputs(&toy, now).motor == expected);
    }
}

static void test_reminder_after_queued_haptics(void)
{
    const uint32_t first_mood = UINT32_MAX - 3000;
    const uint32_t first_reminder = first_mood + 12 * 280;
    const bsp_inputs_t quiet = {0};
    toy_t toy;
    toy_init(&toy, first_mood);
    for (unsigned i = 0; i < 12; ++i) {
        toy_emotion(&toy, i % 2 ? TOY_CALM : TOY_HAPPY, first_mood);
    }
    assert(toy.haptic_count == 24);
    toy_remind(&toy);
    toy_remind(&toy);
    for (uint32_t elapsed = 0; elapsed < 12 * 280; elapsed += 20) {
        const uint32_t now = first_mood + elapsed;
        assert(!toy_step(&toy, &quiet, now, NULL));
        assert(!toy.reminder && toy.remind_pending);
        const bsp_outputs_t output = toy_outputs(&toy, now);
        assert(output.motor == (elapsed % 280 < 200));
    }

    assert(!toy_step(&toy, &quiet, first_reminder - 1, NULL) && !toy.reminder);
    const bsp_outputs_t idle = toy_outputs(&toy, first_reminder - 1);
    const struct { uint32_t elapsed; uint8_t brightness; bool motor; } frames[] = {
        {0, 100, true}, {199, 100, true}, {200, 100, false}, {499, 100, false},
        {500, 0, false}, {999, 0, false}, {1000, 100, false}, {1500, 0, false},
        {2000, 100, false}, {2500, 0, false}, {3000, 100, false}, {3500, 0, false},
        {3999, 0, false}, {4000, 0, false}, {4280, 0, false},
    };
    for (unsigned i = 0; i < sizeof(frames) / sizeof(frames[0]); ++i) {
        const uint32_t now = first_reminder + frames[i].elapsed;
        assert(!toy_step(&toy, &quiet, now, NULL));
        const bsp_outputs_t output = toy_outputs(&toy, now);
        assert(toy.reminder == (frames[i].elapsed < 4000) && !toy.remind_pending);
        assert(output.brightness == frames[i].brightness && output.motor == frames[i].motor);
        assert(output.red == idle.red && output.green == idle.green && output.blue == idle.blue);
        if (toy.reminder) toy_remind(&toy);  // Repeated requests during playback must not schedule another reminder.
    }
}

static void test_emotion_sync_during_feed(void)
{
    toy_t toy;
    toy_breath_t breath;
    const bsp_inputs_t quiet = {0};
    toy_init(&toy, 0);
    toy_feed_wait(&toy, true, 1000);

    toy_emotion(&toy, TOY_CALM, 1100);
    assert(toy.feed_waiting && !toy_outputs(&toy, 1100).motor);
    toy_emotion(&toy, TOY_HAPPY, 5000);
    assert(toy.feed_waiting && toy.emotion == TOY_HAPPY && toy_outputs(&toy, 5000).motor);
    toy_step(&toy, &quiet, 5300, &breath);
    toy_emotion(&toy, TOY_HAPPY, 6000);
    assert(toy.feed_waiting && !toy_outputs(&toy, 6000).motor);

    toy_step(&toy, &quiet, 15999, &breath);
    assert(toy.feed_waiting);
    toy_step(&toy, &quiet, 16000, &breath);
    assert(!toy.feed_waiting);

    toy_feed_wait(&toy, true, 17000);
    toy_feed_result(&toy, TOY_HAPPY, 17100);
    assert(!toy.feed_waiting && !toy_outputs(&toy, 17100).motor);
}

static void assert_emotion_color(const toy_t *toy, uint32_t now, uint8_t red, uint8_t green, uint8_t blue)
{
    const bsp_outputs_t output = toy_outputs(toy, now);
    assert(output.red == red && output.green == green && output.blue == blue);
}

static void test_idle_emotion_breath_light(void)
{
    const uint32_t started = UINT32_MAX - 500;
    const bsp_inputs_t quiet = {0};
    toy_t toy;
    toy_init(&toy, started);
    assert(toy_outputs(&toy, started).brightness == 0);
    toy_emotion(&toy, TOY_HAPPY, started);
    assert(toy_outputs(&toy, started).brightness == 0);
    assert(toy_outputs(&toy, started + 500).brightness == 50);
    toy_emotion(&toy, TOY_HAPPY, started + 500);
    assert(toy_outputs(&toy, started + 1000).brightness == 100);
    assert_emotion_color(&toy, started + 1000, 255, 105, 166);
    assert(toy_outputs(&toy, started + 1500).brightness == 50);
    assert(!toy_step(&toy, &quiet, started + 2000, NULL));
    assert(toy_outputs(&toy, started + 2000).brightness == 0);
}

static void test_idle_squeeze_light(void)
{
    const bsp_inputs_t pressed = {.squeeze = 100};
    const bsp_inputs_t released = {0};
    const uint32_t release_at = UINT32_MAX - 500;
    toy_t toy;
    toy_init(&toy, release_at - 200);
    assert(!toy_step(&toy, &pressed, release_at - 20, NULL));
    assert(toy_outputs(&toy, release_at - 20).brightness == 20);
    assert_emotion_color(&toy, release_at - 20, 66, 216, 121);
    assert(!toy_step(&toy, &released, release_at, NULL));
    assert(toy_outputs(&toy, release_at + 1000).brightness == 10);
    assert_emotion_color(&toy, release_at + 1000, 66, 216, 121);
    assert(!toy_step(&toy, &released, release_at + 2000, NULL));
    assert(toy_outputs(&toy, release_at + 2000).brightness == 0);
    assert_emotion_color(&toy, release_at + 2000, 66, 216, 121);

    assert(!toy_step(&toy, &pressed, release_at + 2100, NULL));
    toy_start(&toy, release_at + 2120);
    assert(toy.phase == TOY_CALIBRATE && toy_outputs(&toy, release_at + 2120).brightness == 20);
    assert(!toy_stop(&toy, &pressed, release_at + 2140, NULL));
    assert(toy.phase == TOY_IDLE && toy_outputs(&toy, release_at + 2140).brightness == 0);
    assert(!toy_step(&toy, &released, release_at + 2160, NULL));
    assert(!toy_step(&toy, &pressed, release_at + 2180, NULL));
    assert(toy_outputs(&toy, release_at + 2180).brightness == 20);
}

static void test_emotion_profile(void)
{
    toy_t toy;
    toy_breath_t breath;
    const bsp_inputs_t grip = { .squeeze = 50 };
    const toy_rgb_t first = {{31, 113, 224}};
    const toy_rgb_t second = {{210, 10, 20}};
    toy_init(&toy, 100);
    toy_step(&toy, &grip, 100, &breath);
    assert(toy.emotion == TOY_CALM && toy.valence == 300 && toy.arousal == 250);
    assert_emotion_color(&toy, 100, 66, 216, 121);

    assert(toy_set_emotion_profile(&toy, TOY_CALM, 300, 250, first, 200));
    assert_emotion_color(&toy, 200, 66, 216, 121);
    assert(toy_set_emotion_profile(&toy, TOY_CALM, 450, 550, first, 500));
    assert(!toy_set_emotion_profile(&toy, TOY_CALM, 450, 550, first, 600));
    assert(toy.valence == 450 && toy.arousal == 550 && toy.color_at == 200);
    assert(toy.haptic_count == 0 && toy.phase == TOY_IDLE && !toy.recording);
    assert_emotion_color(&toy, 700, 48, 164, 172);

    assert(toy_set_emotion_profile(&toy, TOY_CALM, 450, 550, second, 700));
    assert_emotion_color(&toy, 700, 48, 164, 172);
    assert(toy_set_emotion_profile(&toy, TOY_HAPPY, 1000, 0, second, 800));
    assert(!toy_set_emotion_profile(&toy, TOY_HAPPY, 1000, 0, second, 900));
    assert(!toy_set_emotion_profile(&toy, TOY_EMOTION_COUNT, 0, 0, first, 900));
    assert(!toy_set_emotion_profile(&toy, TOY_CALM, -1001, 0, first, 900));
    assert(!toy_set_emotion_profile(&toy, TOY_CALM, 1001, 0, first, 900));
    assert(!toy_set_emotion_profile(&toy, TOY_CALM, 0, 1001, first, 900));
    assert(toy.emotion == TOY_HAPPY && toy.valence == 1000 && toy.arousal == 0 && toy.color_at == 700);
    assert(toy.haptic_count == 2);
    toy_step(&toy, &grip, 999, &breath);
    assert(toy_outputs(&toy, 999).motor);
    toy_step(&toy, &grip, 1000, &breath);
    assert(!toy_outputs(&toy, 1000).motor);
    assert_emotion_color(&toy, 1200, 129, 87, 96);
    assert_emotion_color(&toy, 1700, 210, 10, 20);
    toy_step(&toy, &grip, 1700, &breath);
    assert(toy.haptic_count == 0);

    toy_emotion(&toy, TOY_TIRED, 1750);
    assert(toy.emotion == TOY_TIRED && toy.valence == -400 && toy.arousal == 200);
    assert(toy_outputs(&toy, 1750).motor);
    assert_emotion_color(&toy, 2750, 161, 92, 255);
}

static void test_emotion_profile_during_guide_and_recording(void)
{
    toy_t toy;
    toy_breath_t breath;
    const bsp_inputs_t grip = { .squeeze = 50 };
    const toy_rgb_t first = {{210, 10, 20}};
    const toy_rgb_t second = {{31, 113, 224}};
    toy_init(&toy, 100);
    assert(toy_start_preset(&toy, TOY_GUIDE_BOX, 200));
    assert(toy_set_emotion_profile(&toy, TOY_HAPPY, 400, 800, first, 500));
    assert(toy.phase == TOY_CALIBRATE && toy_remaining(&toy, 500) == 1700 && toy.haptic_count == 0);
    toy_step(&toy, &grip, 2200, &breath);
    assert(toy.phase == TOY_INHALE && toy.guide_preset == TOY_GUIDE_BOX);
    assert(toy_set_emotion_profile(&toy, TOY_HAPPY, 450, 800, first, 2300));
    assert(toy.phase == TOY_INHALE && toy_remaining(&toy, 2300) == 3900);
    assert(toy.haptic_count == 2 && toy.haptic_at == 2200);
    assert_emotion_color(&toy, 2300, 210, 10, 20);
    toy_stop(&toy, NULL, 2400, NULL);
    toy_set_recording(&toy, true, true, 2500);
    assert(toy_set_emotion_profile(&toy, TOY_ANXIOUS, -1000, 1000, second, 2550));
    assert(toy.phase == TOY_IDLE && toy.recording && toy.capturing);
    assert(toy.haptic_count == 2 && toy.haptic_at == 2500);
    assert_emotion_color(&toy, 2550, 210, 10, 20);
    toy_step(&toy, &grip, 2680, &breath);
    assert(toy.haptic_count == 0 && !toy_outputs(&toy, 2680).motor);
    toy_set_recording(&toy, false, false, 3550);
    assert_emotion_color(&toy, 3550, 31, 113, 224);
}

static void test_mood_feedback_deferred_from_calibration(void)
{
    const bsp_inputs_t input = { .squeeze = 50 };
    toy_t toy;
    toy_init(&toy, 0);
    toy_start(&toy, 0);
    for (uint32_t now = 20; now <= 3000; now += 20) {
        if (now == 400 || now == 1500 || now == 2200) {
            toy_emotion(&toy, TOY_HAPPY, now);
        } else if (now == 1460) {
            toy_emotion(&toy, TOY_TIRED, now);
        }
        assert(!toy_step(&toy, &input, now, NULL));
        const bool expected = (now >= 2000 && now < 2100) || (now >= 2180 && now < 2380);
        assert(toy_outputs(&toy, now).motor == expected);
        if (now == 1400) assert_emotion_color(&toy, now, 255, 105, 166);
        if (now == 2500) assert_emotion_color(&toy, now, 255, 105, 166);
    }
}

static void test_mood_feedback_deferred_from_recording(void)
{
    const bsp_inputs_t quiet = {0};
    toy_t toy;
    toy_init(&toy, 0);
    for (uint32_t now = 0; now <= 2000; now += 20) {
        if (now == 20) {
            toy_set_recording(&toy, true, false, now);
        } else if (now == 100) {
            toy_set_recording(&toy, true, true, now);
        } else if (now == 1000) {
            toy_set_recording(&toy, true, false, now);
        } else if (now == 1400) {
            toy_set_recording(&toy, false, false, now);
        }
        if (now == 40 || now == 1380 || now == 1480 || now == 1700) {
            toy_emotion(&toy, TOY_HAPPY, now);
        } else if (now == 500 || now == 1200) {
            toy_emotion(&toy, TOY_TIRED, now);
        }
        assert(!toy_step(&toy, &quiet, now, NULL));
        const bool expected = (now >= 100 && now < 200) || (now >= 1000 && now < 1100) ||
                              (now >= 1180 && now < 1280) || (now >= 1400 && now < 1600);
        assert(toy_outputs(&toy, now).motor == expected);
        if (now >= 100 && now < 1000) assert_emotion_color(&toy, now, 66, 216, 121);
    }
}

static void test_recording_light_smoothing(void)
{
    toy_t toy;
    toy_init(&toy, 0);
    toy_set_recording(&toy, true, true, 0);
    for (uint32_t now = 20; now <= 400; now += 20) {
        toy_update_recording_light(&toy, 104);
        assert(toy_outputs(&toy, now).brightness == 0);
    }

    toy_update_recording_light(&toy, UINT16_MAX);
    assert(toy_outputs(&toy, 420).brightness <= 4);
    for (uint32_t now = 440; now <= 1240; now += 20) {
        toy_update_recording_light(&toy, 0);
        assert(toy_outputs(&toy, now).brightness <= 6);
    }
    assert(toy_outputs(&toy, 1240).brightness == 0);

    for (uint32_t now = 1260; now <= 2460; now += 20) {
        toy_update_recording_light(&toy, 820);
    }
    uint8_t previous = toy_outputs(&toy, 2460).brightness;
    assert(previous == 50);
    for (uint32_t now = 2480; now <= 3680; now += 20) {
        toy_update_recording_light(&toy, 1536);
        const uint8_t current = toy_outputs(&toy, now).brightness;
        assert(current >= previous && current - previous <= 7);
        previous = current;
    }
    assert(previous == 100);
    for (uint32_t now = 3700; now <= 5080; now += 20) {
        toy_update_recording_light(&toy, 0);
        const uint8_t current = toy_outputs(&toy, now).brightness;
        assert(current <= previous && previous - current <= 8);
        previous = current;
    }
    assert(previous == 0);
}

static void test_recording_light_uses_the_mood_palette(void)
{
    static const toy_ws2812_pixel_t palette[TOY_EMOTION_COUNT] = {
        [TOY_ANXIOUS] = {40, 125, 255},
        [TOY_HAPPY] = {255, 105, 166},
        [TOY_CALM] = {66, 216, 121},
        [TOY_TIRED] = {161, 92, 255},
    };
    for (unsigned mood = 0; mood < TOY_EMOTION_COUNT; ++mood) {
        toy_t toy;
        toy_ws2812_pixel_t pixels[12];
        toy_init(&toy, 0);
        toy_emotion(&toy, (toy_emotion_t)mood, 10);
        const bsp_outputs_t idle = toy_outputs(&toy, 1010);
        toy_set_recording(&toy, true, false, 1010);
        toy_set_recording(&toy, true, true, 1030);
        for (uint32_t now = 1030; now <= 2230; now += 20) {
            toy_update_recording_light(&toy, 1536);
        }
        const bsp_outputs_t frame = toy_outputs(&toy, 2230);
        assert(frame.red == idle.red && frame.green == idle.green && frame.blue == idle.blue);
        bsp_light_render(&frame, BSP_LIGHT_RING, 0, 12, pixels);
        for (unsigned pixel = 0; pixel < 12; ++pixel) {
            assert(pixels[pixel].red == palette[mood].red && pixels[pixel].green == palette[mood].green &&
                   pixels[pixel].blue == palette[mood].blue);
        }
    }
}

static void test_deferred_mood_feedback_survives_stop_and_restart(void)
{
    const bsp_inputs_t quiet = {0};
    toy_t toy;
    toy_init(&toy, 0);
    toy_start(&toy, 0);
    for (uint32_t now = 20; now <= 3800; now += 20) {
        if (now == 400) {
            toy_emotion(&toy, TOY_HAPPY, now);
        } else if (now == 1000) {
            assert(!toy_stop(&toy, NULL, now, NULL));
        } else if (now == 1360) {
            toy_start(&toy, now);
        }
        assert(!toy_step(&toy, &quiet, now, NULL));
        const bool expected = (now >= 1000 && now < 1100) || (now >= 1180 && now < 1280) ||
                              (now >= 3360 && now < 3460) || (now >= 3540 && now < 3740);
        assert(toy_outputs(&toy, now).motor == expected);
    }
}

static void test_guide_haptic_priority(void)
{
    toy_t toy;
    nose_t nose = {0};
    toy_breath_t report;
    const bsp_inputs_t quiet = {0};
    const struct { uint32_t begin, end; } motor_on_intervals[] = {
        {2000, 2100}, {5700, 5900}, {6000, 6100}, {6180, 6380},
        {8000, 8100}, {8180, 8380}, {14000, 14100}, {14180, 14280}, {14360, 14560},
        {14680, 14720}, {14800, 14900}, {14980, 15080},
    };
    toy_init(&toy, 0);
    toy_start(&toy, 0);
    nose_set_mode(&nose, NOSE_GUIDING);

    for (uint32_t now = 20; now <= 15200; now += 20) {
        if (now == 5700 || now == 14680) {
            toy_emotion(&toy, TOY_HAPPY, now);
        } else if (now >= 5720 && now <= 5980) {
            toy_emotion(&toy, now % 40 == 0 ? TOY_TIRED : TOY_HAPPY, now);
        } else if (now == 7980 || now == 13980 || now == 14700) {
            toy_emotion(&toy, now == 7980 ? TOY_ANXIOUS : now == 13980 ? TOY_CALM : TOY_TIRED, now);
        }
        if (nose_gesture(&nose, now == 12720, now >= 12720 && now <= 14720, now) == NOSE_LONG_PRESS) {
            assert(now == 14720 && toy.pending_mood_haptic == TOY_MOOD_HAPTIC_COALESCED);
            toy_stop(&toy, NULL, now, NULL);
            assert(toy.phase == TOY_IDLE && toy.pending_mood_haptic == TOY_MOOD_HAPTIC_NONE);
            nose_set_mode(&nose, NOSE_IDLE);
        }
        assert(toy_step(&toy, &quiet, now, &report) == (now == 14000));
        if (now == 6000) assert(toy.phase == TOY_HOLD);
        if (now == 8000) assert(toy.phase == TOY_EXHALE);
        if (now == 14000) assert(toy.phase == TOY_INHALE && report.count == 1);

        bool expected_motor = false;
        for (size_t i = 0; i < sizeof(motor_on_intervals) / sizeof(motor_on_intervals[0]); ++i) {
            expected_motor |= now >= motor_on_intervals[i].begin && now < motor_on_intervals[i].end;
        }
        assert(toy_outputs(&toy, now).motor == expected_motor);
    }
    assert(toy.phase == TOY_IDLE && toy.haptic_count == 0);
}

static void test_standby(void)
{
    toy_t toy;
    toy_breath_t report;
    const bsp_inputs_t quiet = {0};
    const uint32_t idle_ms = 60000;
    const uint32_t boot_at = 100;
    const uint32_t wake_at = boot_at + idle_ms + 20;
    toy_init(&toy, boot_at);
    assert(!toy_update_standby(&toy, boot_at + idle_ms - 1, false));
    assert(toy_update_standby(&toy, boot_at + idle_ms, false));
    assert(!toy_update_standby(&toy, wake_at, true));
    assert(!toy_update_standby(&toy, wake_at + idle_ms - 1, false));

    const uint32_t guide_at = wake_at + idle_ms;
    const uint32_t stop_at = guide_at + idle_ms + 40;
    toy_start(&toy, guide_at);
    for (uint32_t now = guide_at; now < stop_at; now += 20) {
        toy_step(&toy, &quiet, now, &report);
    }
    assert(toy.count > 0 && !toy.haptic_count);
    assert(!toy_update_standby(&toy, stop_at - 20, false));
    toy_stop(&toy, NULL, stop_at, NULL);
    assert(!toy_update_standby(&toy, stop_at, false));
    assert(!toy_step(&toy, &quiet, stop_at + 400, &report));
    assert(toy_update_standby(&toy, stop_at + idle_ms, false));

    const uint32_t record_at = stop_at + idle_ms;
    const uint32_t record_end_at = record_at + idle_ms + 20;
    toy_set_recording(&toy, true, true, record_at);
    assert(!toy_step(&toy, &quiet, record_at + 400, &report) && !toy.haptic_count);
    assert(!toy_update_standby(&toy, record_at + idle_ms, false));
    toy_set_recording(&toy, false, false, record_end_at);
    assert(!toy_step(&toy, &quiet, record_end_at + 400, &report) && !toy.haptic_count);
    toy_remind(&toy);
    assert(!toy_update_standby(&toy, record_end_at + idle_ms, false));

    const uint32_t boot_near_wrap = UINT32_MAX - 5000;
    toy_init(&toy, boot_near_wrap);
    assert(!toy_update_standby(&toy, boot_near_wrap + idle_ms - 1, false));
    assert(toy_update_standby(&toy, boot_near_wrap + idle_ms, false));
}

static void test_three_round_guides(void)
{
    const struct {
        toy_guide_preset_t preset;
        unsigned first_exhale_end, cycle, final_rest;
    } variants[] = {
        {TOY_GUIDE_426, 14000, 12000, 0},
        {TOY_GUIDE_46, 12000, 10000, 0},
        {TOY_GUIDE_BOX, 14000, 16000, 4000},
    };
    const uint32_t start = UINT32_MAX - 1000;
    const bsp_inputs_t quiet = {0};
    for (size_t i = 0; i < sizeof(variants) / sizeof(variants[0]); ++i) {
        const unsigned final_exhale_end = variants[i].first_exhale_end + 2 * variants[i].cycle;
        const unsigned completed_at = final_exhale_end + variants[i].final_rest;
        toy_t toy;
        toy_breath_t report;
        unsigned reports = 0;
        toy_init(&toy, start);
        assert(toy_start_three_rounds(&toy, variants[i].preset, start));
        assert(!toy_start_preset(&toy, TOY_GUIDE_426, start + 20));

        for (unsigned elapsed = 0; elapsed <= completed_at; elapsed += 20) {
            const bsp_inputs_t sample = {.airflow_active = toy.phase == TOY_EXHALE && toy.count == 1};
            if (toy_step(&toy, &sample, start + elapsed, &report)) {
                assert(elapsed == variants[i].first_exhale_end + reports * variants[i].cycle);
                assert(report.completed_at == start + elapsed && report.preset == variants[i].preset);
                assert(report.valid == (reports == 1) && report.count == reports + 1);
                ++reports;
            }
            if (variants[i].final_rest && elapsed == final_exhale_end) {
                assert(toy.phase == TOY_REST && toy_remaining(&toy, start + elapsed) == 4000);
            }
        }

        const uint32_t finished = start + completed_at;
        assert(reports == 3 && toy.phase == TOY_COMPLETE && toy_remaining(&toy, finished) == 3000);
        assert(toy_outputs(&toy, finished).brightness == 0);
        assert(toy_outputs(&toy, finished).motor == !variants[i].final_rest);
        assert(!toy_start_three_rounds(&toy, variants[i].preset, finished + 20));
        assert(!toy_step(&toy, &quiet, finished + 2999, &report));
        assert(toy.phase == TOY_COMPLETE && toy_remaining(&toy, finished + 2999) == 1);
        assert(!toy_step(&toy, &quiet, finished + 3000, &report));
        assert(toy.phase == TOY_IDLE && toy.guide_mode == GUIDE_CONTINUOUS && toy.count == 3);
        const bsp_outputs_t idle = toy_outputs(&toy, finished + 3000);
        assert(idle.brightness == 0 && !idle.motor);
        toy_start(&toy, finished + 3020);
        assert(toy.phase == TOY_CALIBRATE && toy.guide_mode == GUIDE_CONTINUOUS && toy.count == 0 && toy.guide_preset == TOY_GUIDE_426);
    }
}

static void test_stopping_three_round_guide(void)
{
    toy_t toy;
    toy_breath_t report;
    const bsp_inputs_t quiet = {0};
    toy_init(&toy, 0);
    assert(toy_start_three_rounds(&toy, TOY_GUIDE_426, 0));
    for (uint32_t now = 0; now < 38000; now += 20) {
        assert(toy_step(&toy, &quiet, now, &report) == (now == 14000 || now == 26000));
    }
    assert(toy_stop(&toy, &quiet, 38000, &report));
    assert(report.count == 3 && report.completed_at == 38000 && toy.phase == TOY_IDLE && toy.guide_mode == GUIDE_CONTINUOUS);
    assert(!toy_step(&toy, &quiet, 41000, &report) && toy.count == 3);

    assert(toy_start_three_rounds(&toy, TOY_GUIDE_46, 50000));
    for (uint32_t now = 50000; now < 82000; now += 20) {
        assert(toy_step(&toy, &quiet, now, &report) == (now == 62000 || now == 72000));
    }
    // A late poll settles the breath at its original timestamp and still gives COMPLETE 3 seconds.
    assert(toy_step(&toy, &quiet, 82020, &report));
    assert(report.count == 3 && report.completed_at == 82000 && toy_remaining(&toy, 82020) == 3000);
    const uint8_t final_feedback = toy.haptic_count;
    assert(!toy_stop(&toy, &quiet, 82040, &report));
    assert(toy.phase == TOY_IDLE && toy.guide_mode == GUIDE_CONTINUOUS && toy.haptic_count == final_feedback);
    assert(!toy_step(&toy, &quiet, 82200, &report) && !toy_outputs(&toy, 82200).motor);
}

int main(void)
{
    test_nose_gestures();
    test_nose_hold_deadline();
    test_nose_mode_changes();
    test_breathing();
    test_stop_at_exhale_deadline();
    test_timestamped_sample_when_stopping();
    test_ninety_second_nose_guide();
    test_breath_count_beyond_legacy_limit();
    test_long_exhale_guide();
    test_box_guide();
    test_belly_light_follows_offline_guide();
    test_three_round_guides();
    test_stopping_three_round_guide();
    test_calibrated_pressure();
    test_pressure_without_baseline();
    test_timestamped_calibration();
    test_timestamped_exhale();
    test_first_exhale_pressure_sample();
    test_digital_airflow_at_exhale_edges();
    test_digital_airflow_counts_once_until_release();
    test_digital_airflow_active_at_guide_start();
    test_digital_airflow_requires_observed_duration();
    test_microphone_breathing();
    test_microphone_freshness();
    test_microphone_duration_at_window_end();
    test_breath_source_changes();
    test_emotion_sync_during_feed();
    test_idle_emotion_breath_light();
    test_idle_squeeze_light();
    test_emotion_profile();
    test_emotion_profile_during_guide_and_recording();
    test_mood_feedback_deferred_from_calibration();
    test_mood_feedback_deferred_from_recording();
    test_deferred_mood_feedback_survives_stop_and_restart();
    test_guide_haptic_priority();
    test_recording_feedback();
    test_recording_feedback_for_short_capture();
    test_recording_light_smoothing();
    test_recording_light_uses_the_mood_palette();
    test_reminder_after_queued_haptics();
    test_standby();
    puts("Nose timing, breathing, belly light, pressure and microphone fallback, emotion, haptics, recording and standby passed");
    return 0;
}
