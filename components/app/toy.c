#include "toy.h"

#include <limits.h>
#include <stddef.h>

enum { FLOW_THRESHOLD_PA = 20, FLOW_VALID_MS = 500, FLOW_TIMEOUT_MS = 10000 };

static const uint16_t phase_duration[] = {0, 2000, 4000, 2000, 6000, 3000};
static const toy_rgb_t colors[] = {
    [TOY_ANXIOUS] = {{90, 123, 166}}, [TOY_HAPPY] = {{232, 160, 176}},
    [TOY_CALM] = {{169, 203, 176}}, [TOY_TIRED] = {{155, 138, 196}},
};

static uint32_t min_u32(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

static uint8_t blend(uint8_t from, uint8_t to, uint32_t amount, uint32_t duration)
{
    return (from * (duration - amount) + to * amount) / duration;
}

static toy_rgb_t mood_color(const toy_t *toy, uint32_t now)
{
    toy_rgb_t color;
    const uint32_t age = min_u32(now - toy->color_at, 1000);
    for (size_t i = 0; i < 3; ++i) {
        color.channel[i] = blend(toy->color_from.channel[i], colors[toy->emotion].channel[i], age, 1000);
    }
    return color;
}

static void haptic(toy_t *toy, uint32_t now, uint16_t pulse, bool twice)
{
    const uint8_t capacity = sizeof(toy->haptics) / sizeof(toy->haptics[0]);
    if (toy->haptic_count + (twice ? 4 : 2) > capacity) {
        return;
    }
    if (!toy->haptic_count) {
        toy->haptic_at = now;
    }
    // Each pulse is followed by an 80 ms separation from the next pulse.
    for (int i = 0; i < (twice ? 2 : 1); ++i) {
        const uint8_t end = (toy->haptic_head + toy->haptic_count) % capacity;
        toy->haptics[end] = pulse;
        toy->haptics[(end + 1) % capacity] = 80;
        toy->haptic_count += 2;
    }
}

static void advance_haptics(toy_t *toy, uint32_t now)
{
    while (toy->haptic_count && now - toy->haptic_at >= toy->haptics[toy->haptic_head]) {
        toy->haptic_at += toy->haptics[toy->haptic_head];
        toy->haptic_head = (toy->haptic_head + 1) % (sizeof(toy->haptics) / sizeof(toy->haptics[0]));
        --toy->haptic_count;
    }
}

void toy_init(toy_t *toy, uint32_t now)
{
    *toy = (toy_t){ .emotion = TOY_CALM, .color_from = colors[TOY_CALM],
                    .color_at = now, .last_tick = now, .phase_at = now };
}

static void enter(toy_t *toy, toy_phase_t phase, uint32_t at, uint32_t now)
{
    toy->phase = phase;
    toy->phase_at = at;
    if (phase == TOY_INHALE) {
        haptic(toy, now, 100, false);
    } else if (phase == TOY_EXHALE) {
        toy->peak = 0;
        toy->flow_active = false;
        toy->breath_valid = false;
    }
}

void toy_start(toy_t *toy, uint32_t now)
{
    if (toy->phase != TOY_IDLE) {
        return;
    }
    toy->count = 0;
    toy->peak = 0;
    toy->no_flow_ms = 0;
    toy->calibration_count = 0;
    toy->calibration_sum = 0;
    toy->reminder = false;
    enter(toy, TOY_CALIBRATE, now, now);
}

void toy_stop(toy_t *toy, uint32_t now)
{
    toy->haptic_head = 0;
    toy->haptic_count = 0;
    toy->reminder = false;
    toy->remind_pending = false;
    enter(toy, TOY_IDLE, now, now);
}

void toy_emotion(toy_t *toy, toy_emotion_t emotion, uint32_t now)
{
    if (emotion != toy->emotion) {
        advance_haptics(toy, now);
        toy->color_from = mood_color(toy, now);
        toy->color_at = now;
        toy->emotion = emotion;
        haptic(toy, now, 200, false);
    }
}

void toy_remind(toy_t *toy)
{
    if (!toy->reminder) {
        toy->remind_pending = true;
    }
}

static bool sample_exhale(toy_t *toy, uint32_t now, uint32_t elapsed, const bsp_inputs_t *input)
{
    if (toy->pressure > toy->peak) {
        toy->peak = toy->pressure;
    }
    if (toy->breath_valid) {
        return true;
    }
    const bool blowing = input->pressure_available ? toy->pressure > FLOW_THRESHOLD_PA : input->airflow_active;
    if (blowing) {
        if (!toy->flow_active || elapsed > 80) {
            toy->flow_active = true;
            toy->flow_at = now;
        } else if (now - toy->flow_at >= FLOW_VALID_MS) {
            toy->breath_valid = true;
            toy->no_flow_ms = 0;
            return true;
        }
    } else {
        toy->flow_active = false;
    }
    toy->no_flow_ms += elapsed;
    return toy->no_flow_ms < FLOW_TIMEOUT_MS;
}

static bool step_phase(toy_t *toy, uint32_t now, uint32_t elapsed, const bsp_inputs_t *input, toy_breath_t *breath)
{
    const uint32_t age = now - toy->phase_at;
    const uint16_t duration = phase_duration[toy->phase];
    if (toy->phase == TOY_IDLE) {
        return false;
    }
    const uint32_t end = toy->phase_at + duration;
    if (toy->phase == TOY_EXHALE) {
        const uint32_t sample_start = age - min_u32(elapsed, age);
        const uint32_t sample_end = min_u32(age, duration);
        if (sample_start <= sample_end &&
            !sample_exhale(toy, toy->phase_at + sample_end, sample_end - sample_start, input)) {
            toy_stop(toy, now);
            return false;
        }
    }
    if (age < duration) {
        return false;
    }
    switch (toy->phase) {
    case TOY_CALIBRATE:
        toy->baseline = toy->calibration_sum / (toy->calibration_count ? toy->calibration_count : 1);
        enter(toy, TOY_INHALE, end, now);
        break;
    case TOY_INHALE:
        enter(toy, TOY_HOLD, end, now);
        break;
    case TOY_HOLD:
        enter(toy, TOY_EXHALE, end, now);
        break;
    case TOY_EXHALE:
        *breath = (toy_breath_t){ ++toy->count, toy->breath_valid, toy->peak };
        haptic(toy, now, 80, true);
        enter(toy, toy->count == 3 ? TOY_COMPLETE : TOY_INHALE, end, now);
        return true;
    case TOY_COMPLETE:
        enter(toy, TOY_IDLE, end, now);
        break;
    case TOY_IDLE:
        break;
    }
    return false;
}

bool toy_step(toy_t *toy, const bsp_inputs_t *input, uint32_t now, toy_breath_t *breath)
{
    const uint32_t elapsed = now - toy->last_tick;
    toy->last_tick = now;
    advance_haptics(toy, now);
    if (input->nose_pressed) {
        toy_start(toy, now);
    }
    if (input->pressure_available && toy->phase == TOY_CALIBRATE &&
        now - toy->phase_at < phase_duration[TOY_CALIBRATE]) {
        toy->calibration_sum += input->pressure_pa;
        ++toy->calibration_count;
    }
    const int32_t pressure = (int32_t)input->pressure_pa - toy->baseline;
    toy->pressure = pressure < INT16_MIN ? INT16_MIN : pressure > INT16_MAX ? INT16_MAX : pressure;
    if (input->squeeze == 0 && toy->squeeze > 0) {
        toy->release_at = now;
        toy->release_squeeze = toy->squeeze;
    }
    toy->squeeze = input->squeeze;

    const bool report = step_phase(toy, now, elapsed, input, breath);
    if (toy->reminder && now - toy->reminder_at >= 4000) {
        toy->reminder = false;
    }
    if (toy->remind_pending && toy->phase == TOY_IDLE) {
        toy->remind_pending = false;
        toy->reminder = true;
        toy->reminder_at = now;
        haptic(toy, now, 200, false);
    }
    return report;
}

uint16_t toy_remaining(const toy_t *toy, uint32_t now)
{
    uint16_t duration = phase_duration[toy->phase];
    return duration - min_u32(now - toy->phase_at, duration);
}

static uint8_t brightness(const toy_t *toy, uint32_t now)
{
    const uint32_t age = phase_duration[toy->phase] - toy_remaining(toy, now);
    switch (toy->phase) {
    case TOY_INHALE: return blend(20, 100, age, 4000);
    case TOY_HOLD: return 100;
    case TOY_EXHALE: return blend(100, 20, age, 6000);
    case TOY_COMPLETE: return 20;
    case TOY_CALIBRATE: return 20;
    case TOY_IDLE: return toy->reminder ? (now - toy->reminder_at < 2000 ? 100 : 0) : 20;
    }
    return 0;
}

static uint8_t shade(uint8_t channel, uint8_t grip)
{
    if (grip <= 50) {
        return blend(blend(channel, 255, 25, 100), channel, grip, 50);
    }
    return blend(channel, blend(channel, 0, 25, 100), grip - 50, 50);
}

static uint8_t grip_shade(uint8_t squeeze)
{
    if (squeeze == 0) {
        return 0;
    }
    return squeeze <= 50 ? 50 : 100;
}

bsp_outputs_t toy_outputs(const toy_t *toy, uint32_t now)
{
    const toy_rgb_t color = mood_color(toy, now);
    const uint32_t release_age = min_u32(now - toy->release_at, 2000);
    const uint8_t grip = toy->squeeze ? toy->squeeze :
        blend(toy->release_squeeze, 0, release_age, 2000);
    const uint8_t tint = toy->squeeze ? grip_shade(toy->squeeze) :
        blend(grip_shade(toy->release_squeeze), 0, release_age, 2000);
    const uint8_t halo = blend(30, 100, grip, 100);
    return (bsp_outputs_t){ shade(color.channel[0], tint), shade(color.channel[1], tint),
                            shade(color.channel[2], tint), brightness(toy, now), halo,
                            toy->haptic_count != 0 && (toy->haptic_head % 2) == 0 };
}
