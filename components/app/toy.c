#include "toy.h"
#include "interaction_profile.h"

#include <limits.h>
#include <stddef.h>
#include <string.h>

enum { FLOW_THRESHOLD_PA = 20, FLOW_VALID_MS = 500, FLOW_SAMPLE_GAP_MS = 80,
       FEED_TIMEOUT_MS = 15000, STANDBY_MS = TOY_V7_CONTROLS ? 10000 : 60000,
       GUIDE_CALIBRATION_MS = 2000, GUIDE_INHALE_MS = 4000,
       GUIDE_FINITE_ROUNDS = 3, GUIDE_NOSE_ROUNDS = 25, GUIDE_COMPLETE_MS = 3000 };
enum { MIC_CALIBRATION_MIN_WINDOWS = 20, MIC_CALIBRATION_MAX_WINDOWS = 100,
       MIC_AIRFLOW_MIN_THRESHOLD = 80, MIC_AIRFLOW_BASELINE_GAIN = 3, MIC_AIRFLOW_MARGIN = 24,
       MIC_AIRFLOW_LOW_PERCENT = 30, MIC_AIRFLOW_WINDOW_MS = 20, MIC_AIRFLOW_FRESH_MS = 60,
       MIC_AIRFLOW_SETTLE_MS = 240 };
enum { HAPTIC_SHORT_MS = 100, HAPTIC_LONG_MS = 200, HAPTIC_GAP_MS = 80 };
enum { REMINDER_ON_MS = TOY_V7_CONTROLS ? 2000 : 500, REMINDER_PERIOD_MS = 2 * REMINDER_ON_MS,
       REMINDER_DURATION_MS = 4000 };
enum { BREATH_LIGHT_RISE_MS = 1000, BREATH_LIGHT_PERIOD_MS = 2 * BREATH_LIGHT_RISE_MS };
enum { GUIDE_LIGHT_MIN = TOY_V7_CONTROLS ? 20 : 0, LIGHT_MAX = 100,
       POCKET_IDLE_LIGHT = 20, POCKET_RECORD_MAX = 60 };
enum { SQUEEZE_LIGHT_LEVEL = 20, SQUEEZE_RELEASE_MS = 2000 };
enum { RECORD_LEVEL_QUIET = 104, RECORD_LEVEL_MAX = 1536, RECORD_FILTER_SCALE = 256,
       RECORD_LIGHT_RISE_DIVISOR = 8, RECORD_LIGHT_FALL_DIVISOR = 12 };

static const struct {
    uint16_t hold_ms, exhale_ms, rest_ms;
} guide_timing[TOY_GUIDE_COUNT] = {
    [TOY_GUIDE_426] = { .hold_ms = 2000, .exhale_ms = 6000 },
    [TOY_GUIDE_46] = { .exhale_ms = 6000 },
    [TOY_GUIDE_BOX] = { .hold_ms = 4000, .exhale_ms = 4000, .rest_ms = 4000 },
};
static const struct {
    int16_t valence;
    uint16_t arousal;
    toy_rgb_t color, light;
} emotion_defaults[TOY_EMOTION_COUNT] = {
    [TOY_ANXIOUS] = { .valence = -600, .arousal = 700, .color = {{90, 123, 166}}, .light = {{40, 125, 255}} },
    [TOY_HAPPY] = { .valence = 700, .arousal = 600, .color = {{232, 160, 176}}, .light = {{255, 105, 166}} },
    [TOY_CALM] = { .valence = 300, .arousal = 250, .color = {{169, 203, 176}}, .light = {{66, 216, 121}} },
    [TOY_TIRED] = { .valence = -400, .arousal = 200, .color = {{155, 138, 196}}, .light = {{161, 92, 255}} },
};

static uint8_t brightness(const toy_t *toy, uint32_t now);

static uint16_t phase_duration(const toy_t *toy)
{
    switch (toy->phase) {
    case TOY_CALIBRATE: return GUIDE_CALIBRATION_MS;
    case TOY_INHALE: return GUIDE_INHALE_MS;
    case TOY_HOLD: return guide_timing[toy->guide_preset].hold_ms;
    case TOY_EXHALE: return guide_timing[toy->guide_preset].exhale_ms;
    case TOY_REST: return guide_timing[toy->guide_preset].rest_ms;
    case TOY_COMPLETE: return GUIDE_COMPLETE_MS;
    case TOY_IDLE: return 0;
    }
    return 0;
}

static uint32_t min_u32(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

static uint8_t blend(uint8_t from, uint8_t to, uint32_t amount, uint32_t duration)
{
    return (from * (duration - amount) + to * amount) / duration;
}

static uint32_t squeeze_release_age(const toy_t *toy, uint32_t now)
{
    return min_u32(now - toy->release_at, SQUEEZE_RELEASE_MS);
}

static uint8_t breath_light(uint32_t elapsed, uint8_t minimum, uint8_t maximum)
{
    const uint32_t pulse = elapsed % BREATH_LIGHT_PERIOD_MS;
    const uint32_t rise = pulse <= BREATH_LIGHT_RISE_MS ? pulse : BREATH_LIGHT_PERIOD_MS - pulse;
    return blend(minimum, maximum, rise, BREATH_LIGHT_RISE_MS);
}

static bool reminder_active(const toy_t *toy, uint32_t now)
{
    return toy->reminder && now - toy->reminder_at < REMINDER_DURATION_MS;
}

static bool same_color(toy_rgb_t first, toy_rgb_t second)
{
    return memcmp(first.channel, second.channel, sizeof(first.channel)) == 0;
}

static toy_rgb_t light_color_target(toy_emotion_t emotion, toy_rgb_t color)
{
    // Keep the PRD RGB on the wire. Tune the matching palette color for the LEDs.
    return same_color(color, emotion_defaults[emotion].color) ? emotion_defaults[emotion].light : color;
}

toy_rgb_t toy_light_color(const toy_t *toy, uint32_t now)
{
    toy_rgb_t color;
    const toy_rgb_t target = light_color_target(toy->emotion, toy->color_target);
    const uint32_t age = min_u32(now - toy->color_at, 1000);
    for (size_t i = 0; i < 3; ++i) {
        color.channel[i] = blend(toy->color_from.channel[i], target.channel[i], age, 1000);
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
        toy->haptics[(end + 1) % capacity] = HAPTIC_GAP_MS;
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

static bool motor_on(const toy_t *toy)
{
    return toy->haptic_count != 0 && (toy->haptic_head % 2) == 0;
}

static void clear_haptics(toy_t *toy)
{
    toy->haptic_head = 0;
    toy->haptic_count = 0;
    if (toy->pending_mood_haptic == TOY_MOOD_HAPTIC_GUIDE) {
        toy->pending_mood_haptic = TOY_MOOD_HAPTIC_NONE;
    }
}

static void play_pending_mood_haptic(toy_t *toy, uint32_t now)
{
    if (toy->pending_mood_haptic == TOY_MOOD_HAPTIC_NONE || toy->haptic_count ||
        toy->recording || toy->phase == TOY_CALIBRATE) {
        return;
    }
    // Keep the entire pulse and trailing gap clear of the next breathing cue.
    if (toy->phase != TOY_IDLE && toy_remaining(toy, now) < HAPTIC_LONG_MS + HAPTIC_GAP_MS) {
        return;
    }
    toy->pending_mood_haptic = TOY_MOOD_HAPTIC_NONE;
    haptic(toy, now, HAPTIC_LONG_MS, false);
}

void toy_init(toy_t *toy, uint32_t now)
{
    *toy = (toy_t){ .guide_preset = TOY_GUIDE_426, .emotion = TOY_CALM,
                    .valence = emotion_defaults[TOY_CALM].valence, .arousal = emotion_defaults[TOY_CALM].arousal,
                    .color_from = emotion_defaults[TOY_CALM].light, .color_target = emotion_defaults[TOY_CALM].color,
                    .color_at = now, .phase_at = now, .activity_at = now };
}

static void enter(toy_t *toy, toy_phase_t phase, uint32_t at, uint32_t now)
{
    toy->phase = phase;
    toy->phase_at = at;
    toy->flow_source = TOY_FLOW_NONE;
    toy->mic_airflow_active = false;
    if (phase == TOY_INHALE || phase == TOY_HOLD || phase == TOY_EXHALE) {
        haptic(toy, now, HAPTIC_SHORT_MS, false);
    }
    if (phase == TOY_EXHALE) {
        toy->peak_valid = false;
        toy->flow_active = false;
        toy->breath_valid = false;
    }
}

static bool start_guide(toy_t *toy, toy_guide_preset_t preset, toy_guide_mode_t mode, uint32_t now)
{
    if ((unsigned)preset >= TOY_GUIDE_COUNT || toy->phase != TOY_IDLE || toy->recording) {
        return false;
    }
    toy->guide_preset = preset;
    toy->guide_mode = mode;
    toy->count = 0;
    toy->pressure_valid = false;
    toy->peak_valid = false;
    toy->digital_airflow_armed = false;
    toy->calibration_count = 0;
    toy->calibration_sum = 0;
    toy->mic_airflow_calibration_count = 0;
    toy->mic_airflow_calibration_sum = 0;
    toy->mic_airflow_threshold = 0;
    toy->mic_airflow_calibrated = false;
    toy->calibration_brightness = brightness(toy, now);
    toy->calibration_color = toy_light_color(toy, now);
    toy->emotion_pulse = false;
    toy->squeeze_light_suppressed = false;
    toy->reminder = false;
    toy->feed_waiting = false;
    clear_haptics(toy);
    enter(toy, TOY_CALIBRATE, now, now);
    return true;
}

bool toy_start_preset(toy_t *toy, toy_guide_preset_t preset, uint32_t now)
{
    return start_guide(toy, preset, GUIDE_CONTINUOUS, now);
}

bool toy_start_three_rounds(toy_t *toy, toy_guide_preset_t preset, uint32_t now)
{
    return start_guide(toy, preset, GUIDE_THREE_ROUNDS, now);
}

bool toy_start_nose_guide(toy_t *toy, uint32_t now)
{
    // 25 complete 4-2-6 cycles after the initial two-second calibration.
    return start_guide(toy, TOY_GUIDE_426, GUIDE_NOSE, now);
}

void toy_start(toy_t *toy, uint32_t now)
{
    toy_start_preset(toy, TOY_GUIDE_426, now);
}

static void complete_exhale(toy_t *toy, toy_breath_t *breath)
{
    if (toy->count < UINT32_MAX) {
        ++toy->count;
    }
    if (breath) {
        *breath = (toy_breath_t){
            .count = toy->count, .completed_at = toy->phase_at + phase_duration(toy), .valid = toy->breath_valid,
            .peak = toy->peak, .peak_valid = toy->peak_valid, .preset = toy->guide_preset,
        };
    }
}

void toy_emotion(toy_t *toy, toy_emotion_t emotion, uint32_t now)
{
    if ((unsigned)emotion >= TOY_EMOTION_COUNT) {
        return;
    }
    toy_set_emotion_profile(toy, emotion, emotion_defaults[emotion].valence, emotion_defaults[emotion].arousal,
                            emotion_defaults[emotion].color, now);
}

bool toy_set_emotion_profile(toy_t *toy, toy_emotion_t emotion, int16_t valence, uint16_t arousal, toy_rgb_t color,
                             uint32_t now)
{
    if ((unsigned)emotion >= TOY_EMOTION_COUNT || valence < -1000 || valence > 1000 || arousal > 1000) {
        return false;
    }
    const bool emotion_changed = emotion != toy->emotion;
    const bool color_changed = !same_color(color, toy->color_target);
    if (!emotion_changed && !color_changed && valence == toy->valence && arousal == toy->arousal) {
        return false;
    }

    const bool light_changed = !same_color(light_color_target(toy->emotion, toy->color_target),
                                          light_color_target(emotion, color));
    if (light_changed) {
        toy->color_from = toy_light_color(toy, now);
        toy->color_at = now;
    }
    toy->color_target = color;
    toy->emotion = emotion;
    toy->valence = valence;
    toy->arousal = arousal;
    if (!TOY_V7_CONTROLS && (emotion_changed || light_changed) && toy->phase == TOY_IDLE && !toy->recording &&
        !toy->feed_waiting && !reminder_active(toy, now)) {
        toy->emotion_pulse = true;
        toy->emotion_pulse_at = now;
        toy->squeeze_light_suppressed = false;
    }
    if (!emotion_changed) {
        return true;
    }
    if (toy->phase == TOY_CALIBRATE || toy->recording) {
        // These modes suppress emotion vibration through calibration or the entire recording operation.
        toy->pending_mood_haptic = TOY_MOOD_HAPTIC_DEFERRED;
        return true;
    }
    advance_haptics(toy, now);
    if (toy->phase == TOY_IDLE && toy->pending_mood_haptic != TOY_MOOD_HAPTIC_DEFERRED) {
        haptic(toy, now, HAPTIC_LONG_MS, false);
        return true;
    }
    if (toy->pending_mood_haptic == TOY_MOOD_HAPTIC_NONE) {
        toy->pending_mood_haptic = TOY_MOOD_HAPTIC_GUIDE;
    }
    play_pending_mood_haptic(toy, now);
    return true;
}

bool toy_feed_wait(toy_t *toy, bool waiting, uint32_t now)
{
    if (waiting && (toy->phase != TOY_IDLE || toy->recording || reminder_active(toy, now))) {
        return false;
    }
    toy->feed_waiting = waiting;
    toy->feed_wait_at = now;
    if (waiting) {
        toy->emotion_pulse = false;
    }
    return true;
}

bool toy_feed_wait_active(const toy_t *toy, uint32_t now)
{
    return toy->feed_waiting && toy->phase == TOY_IDLE && !toy->recording && now - toy->feed_wait_at < FEED_TIMEOUT_MS;
}

void toy_feed_result(toy_t *toy, toy_emotion_t emotion, uint32_t now)
{
    toy_feed_wait(toy, false, now);
    toy_emotion(toy, emotion, now);
}

void toy_set_recording(toy_t *toy, bool busy, bool capturing, uint32_t now)
{
    if (busy && !toy->recording) {
        toy->feed_waiting = false;
        toy->emotion_pulse = false;
        toy->squeeze_light_suppressed = false;
        toy->recording_color = toy_light_color(toy, now);
    }
    toy->recording = busy;
    if (toy->capturing == capturing) {
        return;
    }
    toy->capturing = capturing;
    if (capturing) {
        toy->capture_started_at = now;
        toy->recording_level_q8 = 0;
        toy->recording_brightness_q8 = 0;
        clear_haptics(toy);
        toy->reminder = false;
    } else {
        // Keep any remaining part of the start pulse and its separation from the two end pulses.
        advance_haptics(toy, now);
    }
    haptic(toy, now, HAPTIC_SHORT_MS, !capturing);
}

void toy_update_recording_light(toy_t *toy, uint16_t pcm_level)
{
    const uint32_t input = min_u32(pcm_level, RECORD_LEVEL_MAX) * RECORD_FILTER_SCALE;
    const uint32_t level = (3 * toy->recording_level_q8 + input) / 4;
    toy->recording_level_q8 = level;

    const uint32_t quiet = RECORD_LEVEL_QUIET * RECORD_FILTER_SCALE;
    const uint32_t target = level <= quiet ? 0 : (level - quiet) * LIGHT_MAX / (RECORD_LEVEL_MAX - RECORD_LEVEL_QUIET);
    const uint32_t current = toy->recording_brightness_q8;
    // Smooth the displayed level separately so distinct syllables form a rounded rise and fall.
    const uint32_t divisor = target > current ? RECORD_LIGHT_RISE_DIVISOR : RECORD_LIGHT_FALL_DIVISOR;
    toy->recording_brightness_q8 = ((divisor - 1) * current + target) / divisor;
}

void toy_remind(toy_t *toy)
{
    if (!toy->reminder) {
        toy->remind_pending = true;
    }
}

static void update_pressure(toy_t *toy, const bsp_inputs_t *input)
{
    toy->pressure_valid = input->pressure_available && toy->calibration_count != 0 &&
                          toy->phase != TOY_IDLE && toy->phase != TOY_CALIBRATE;
    if (toy->pressure_valid) {
        const int32_t pressure = (int32_t)input->pressure_pa - toy->baseline;
        // The lowest int16_t value is reserved for an unavailable reading on the wire.
        toy->pressure = pressure <= INT16_MIN ? INT16_MIN + 1 : pressure > INT16_MAX ? INT16_MAX : pressure;
    }
}

static bool mic_window_fresh(const bsp_inputs_t *input, uint32_t now)
{
    return input->mic_airflow_enabled && input->mic_airflow_available &&
           now - input->mic_airflow_sample_ms <= MIC_AIRFLOW_FRESH_MS;
}

static bool observe_mic_airflow(toy_t *toy, const bsp_inputs_t *input, uint32_t now)
{
    const bool same_stream = toy->mic_airflow_seen && input->mic_airflow_epoch == toy->mic_airflow_epoch;
    if (!mic_window_fresh(input, now) || (same_stream && input->mic_airflow_sequence == toy->mic_airflow_sequence)) {
        return false;
    }
    if (toy->flow_source == TOY_FLOW_MIC &&
        (!same_stream || input->mic_airflow_sequence - toy->mic_airflow_sequence != 1 ||
         input->mic_airflow_sample_ms - toy->mic_airflow_at > MIC_AIRFLOW_FRESH_MS)) {
        toy->flow_active = false;
    }
    toy->mic_airflow_seen = true;
    toy->mic_airflow_sequence = input->mic_airflow_sequence;
    toy->mic_airflow_epoch = input->mic_airflow_epoch;
    toy->mic_airflow_at = input->mic_airflow_sample_ms;
    const uint32_t age = toy->mic_airflow_at - toy->phase_at;
    if (toy->phase == TOY_CALIBRATE && age >= MIC_AIRFLOW_WINDOW_MS && age < GUIDE_CALIBRATION_MS &&
        !toy->haptic_count && toy->mic_airflow_calibration_count < MIC_CALIBRATION_MAX_WINDOWS) {
        toy->mic_airflow_calibration_sum += input->mic_airflow_low;
        ++toy->mic_airflow_calibration_count;
    }
    return true;
}

static void finish_mic_calibration(toy_t *toy)
{
    if (toy->mic_airflow_calibration_count < MIC_CALIBRATION_MIN_WINDOWS) {
        return;
    }
    const uint32_t mean = toy->mic_airflow_calibration_sum / toy->mic_airflow_calibration_count;
    const uint32_t threshold = MIC_AIRFLOW_BASELINE_GAIN * mean + MIC_AIRFLOW_MARGIN;
    toy->mic_airflow_threshold = threshold < MIC_AIRFLOW_MIN_THRESHOLD ?
        MIC_AIRFLOW_MIN_THRESHOLD : min_u32(threshold, UINT16_MAX);
    toy->mic_airflow_calibrated = true;
}

static void sample_exhale(toy_t *toy, const bsp_inputs_t *input, uint32_t now, bool phase_pressure, bool phase_mic)
{
    if (phase_pressure && (!toy->peak_valid || toy->pressure > toy->peak)) {
        toy->peak = toy->pressure;
        toy->peak_valid = true;
    }
    const toy_flow_source_t previous_source = toy->flow_source;
    bool blowing = false;
    uint32_t sample_ms = now;
    toy->mic_airflow_active = false;
    if (phase_pressure) {
        toy->flow_source = TOY_FLOW_PRESSURE;
        blowing = toy->pressure > FLOW_THRESHOLD_PA;
        sample_ms = input->pressure_sample_ms;
    } else if (!input->airflow_unavailable) {
        toy->flow_source = TOY_FLOW_DIGITAL;
        blowing = toy->digital_airflow_armed && input->airflow_active;
    } else if (phase_mic) {
        toy->flow_source = TOY_FLOW_MIC;
        sample_ms = toy->mic_airflow_at;
        blowing = input->mic_airflow_total != 0 && input->mic_airflow_low >= toy->mic_airflow_threshold &&
                  100u * input->mic_airflow_low >= MIC_AIRFLOW_LOW_PERCENT * input->mic_airflow_total;
        toy->mic_airflow_active = blowing;
    } else {
        toy->flow_source = TOY_FLOW_NONE;
    }
    if (toy->breath_valid) {
        return;
    }
    if (!blowing) {
        toy->flow_active = false;
    } else if (!toy->flow_active || previous_source != toy->flow_source ||
               sample_ms - toy->flow_sample_ms > FLOW_SAMPLE_GAP_MS) {
        toy->flow_active = true;
        toy->flow_at = sample_ms;
        if (toy->flow_source == TOY_FLOW_MIC) {
            toy->flow_mic_start_sequence = toy->mic_airflow_sequence;
        }
    } else if (sample_ms - toy->flow_at >= FLOW_VALID_MS &&
               (toy->flow_source != TOY_FLOW_MIC ||
                toy->mic_airflow_sequence - toy->flow_mic_start_sequence >= FLOW_VALID_MS / MIC_AIRFLOW_WINDOW_MS)) {
        toy->breath_valid = true;
        if (toy->flow_source == TOY_FLOW_DIGITAL) {
            toy->digital_airflow_armed = false;
        }
    }
    toy->flow_sample_ms = sample_ms;
}

static void sample_exhale_window(toy_t *toy, const bsp_inputs_t *input, uint32_t now, uint16_t duration,
                                 bool new_mic_window)
{
    const bool phase_pressure = toy->pressure_valid && input->pressure_sample_ms - toy->phase_at <= duration;
    const uint32_t mic_age = toy->mic_airflow_at - toy->phase_at;
    const uint32_t haptic_end = toy->haptic_at - toy->phase_at;
    const bool phase_mic = input->airflow_unavailable && toy->mic_airflow_calibrated &&
        (new_mic_window || toy->flow_source == TOY_FLOW_MIC) && mic_window_fresh(input, now) &&
        mic_age >= MIC_AIRFLOW_SETTLE_MS && mic_age <= duration && !toy->haptic_count &&
        (haptic_end > duration || mic_age >= haptic_end);
    if (now - toy->phase_at <= duration || phase_pressure || phase_mic) {
        sample_exhale(toy, input, now, phase_pressure, phase_mic);
    }
}

static void return_to_idle(toy_t *toy, uint32_t now)
{
    toy->guide_mode = GUIDE_CONTINUOUS;
    toy->reminder = false;
    toy->pressure_valid = false;
    toy->peak_valid = false;
    enter(toy, TOY_IDLE, now, now);
}

bool toy_stop(toy_t *toy, const bsp_inputs_t *input, uint32_t now, toy_breath_t *breath)
{
    if (toy->phase == TOY_IDLE) {
        return false;
    }
    toy->squeeze_light_suppressed = true;
    if (toy->phase == TOY_COMPLETE) {
        return_to_idle(toy, now);
        return false;
    }
    const uint16_t duration = phase_duration(toy);
    const bool completed = toy->phase == TOY_EXHALE && now - toy->phase_at >= duration;
    const bool interrupting_pulse = motor_on(toy);
    if (completed) {
        if (input) {
            advance_haptics(toy, now);
            const bool new_mic_window = observe_mic_airflow(toy, input, now);
            update_pressure(toy, input);
            sample_exhale_window(toy, input, now, duration, new_mic_window);
        }
        complete_exhale(toy, breath);
    }
    clear_haptics(toy);
    return_to_idle(toy, now);
    if (interrupting_pulse) {
        // The odd queue position gives the two stop pulses a clean leading off interval.
        toy->haptic_head = 1;
        toy->haptic_count = 1;
        toy->haptic_at = now;
        toy->haptics[1] = HAPTIC_GAP_MS;
    }
    haptic(toy, now, HAPTIC_SHORT_MS, true);
    return completed;
}

static void step_after_breath(toy_t *toy, uint32_t end, uint32_t now)
{
    if (toy->guide_mode == GUIDE_THREE_ROUNDS && toy->count >= GUIDE_FINITE_ROUNDS) {
        // Give the completion display its full interval even if the phase poll was late.
        enter(toy, TOY_COMPLETE, now, now);
    } else {
        enter(toy, TOY_INHALE, end, now);
    }
}

static bool step_phase(toy_t *toy, uint32_t now, const bsp_inputs_t *input, bool new_mic_window, toy_breath_t *breath)
{
    const uint32_t age = now - toy->phase_at;
    const uint16_t duration = phase_duration(toy);
    if (toy->phase == TOY_IDLE) {
        return false;
    }
    const uint32_t end = toy->phase_at + duration;
    if (toy->phase == TOY_EXHALE) {
        sample_exhale_window(toy, input, now, duration, new_mic_window);
    }
    if (age < duration) {
        return false;
    }
    switch (toy->phase) {
    case TOY_CALIBRATE:
        if (toy->calibration_count > 0) {
            toy->baseline = toy->calibration_sum / toy->calibration_count;
        }
        finish_mic_calibration(toy);
        enter(toy, TOY_INHALE, end, now);
        update_pressure(toy, input);
        break;
    case TOY_INHALE:
        enter(toy, guide_timing[toy->guide_preset].hold_ms ? TOY_HOLD : TOY_EXHALE, end, now);
        break;
    case TOY_HOLD:
        enter(toy, TOY_EXHALE, end, now);
        break;
    case TOY_EXHALE:
        if (toy->guide_mode == GUIDE_NOSE && toy->count + 1 == GUIDE_NOSE_ROUNDS) {
            // This tick already sampled airflow. Settle the final breath and give the usual two stop pulses.
            return toy_stop(toy, NULL, now, breath);
        }
        complete_exhale(toy, breath);
        haptic(toy, now, HAPTIC_SHORT_MS, false);
        if (guide_timing[toy->guide_preset].rest_ms) {
            enter(toy, TOY_REST, end, now);
        } else {
            step_after_breath(toy, end, now);
        }
        return true;
    case TOY_REST:
        step_after_breath(toy, end, now);
        break;
    case TOY_COMPLETE:
        return_to_idle(toy, now);
        break;
    case TOY_IDLE:
        break;
    }
    if (toy->phase == TOY_EXHALE) {
        const uint16_t exhale_duration = phase_duration(toy);
        const bool phase_pressure = toy->pressure_valid && input->pressure_sample_ms - toy->phase_at <= exhale_duration;
        // Digital airflow starts at this confirmed poll, even if entering exhale was delayed.
        const bool phase_digital = !input->airflow_unavailable && now - toy->phase_at <= exhale_duration;
        if (phase_pressure || phase_digital) {
            sample_exhale(toy, input, now, phase_pressure, false);
        }
    }
    return false;
}

bool toy_step(toy_t *toy, const bsp_inputs_t *input, uint32_t now, toy_breath_t *breath)
{
    advance_haptics(toy, now);
    play_pending_mood_haptic(toy, now);
    const bool new_mic_window = observe_mic_airflow(toy, input, now);
    // Observe releases in every phase. An unavailable input provides no evidence of a release.
    if (!input->airflow_unavailable && !input->airflow_active) {
        toy->digital_airflow_armed = true;
    }
    if (toy->feed_waiting && !toy_feed_wait_active(toy, now)) {
        toy->feed_waiting = false;
    }
    if (input->pressure_available && input->pressure_pa != BSP_PRESSURE_UNAVAILABLE && toy->phase == TOY_CALIBRATE &&
        input->pressure_sample_ms - toy->phase_at < GUIDE_CALIBRATION_MS &&
        (!toy->calibration_count || input->pressure_sample_ms != toy->calibration_sample_ms)) {
        toy->calibration_sum += input->pressure_pa;
        ++toy->calibration_count;
        toy->calibration_sample_ms = input->pressure_sample_ms;
    }
    update_pressure(toy, input);
    if (input->squeeze == 0 && toy->squeeze > 0) {
        toy->release_at = now;
        toy->release_squeeze = toy->squeeze;
    } else if (input->squeeze > 0 && toy->squeeze == 0) {
        toy->squeeze_light_suppressed = false;
    } else if (toy->release_squeeze && squeeze_release_age(toy, now) == SQUEEZE_RELEASE_MS) {
        toy->release_squeeze = 0;
    }
    toy->squeeze = input->squeeze;

    const bool report = step_phase(toy, now, input, new_mic_window, breath);
    toy->reminder = reminder_active(toy, now);
    if (now - toy->emotion_pulse_at >= BREATH_LIGHT_PERIOD_MS) {
        toy->emotion_pulse = false;
    }
    if (toy->remind_pending && toy->phase == TOY_IDLE && !toy->recording && !toy->feed_waiting && !toy->haptic_count) {
        // Start the light and its pulse together after earlier feedback has finished.
        toy->remind_pending = false;
        toy->reminder = true;
        toy->emotion_pulse = false;
        toy->reminder_at = now;
        haptic(toy, now, HAPTIC_LONG_MS, false);
    }
    return report;
}

bool toy_update_standby(toy_t *toy, uint32_t now, bool interaction)
{
    if (interaction || toy->phase != TOY_IDLE || toy->recording || toy->squeeze || toy->feed_waiting ||
        toy->reminder || toy->remind_pending || toy->haptic_count) {
        toy->activity_at = now;
    }
    return now - toy->activity_at >= STANDBY_MS;
}

static uint8_t brightness(const toy_t *toy, uint32_t now)
{
    const uint16_t duration = phase_duration(toy);
    const uint32_t age = min_u32(now - toy->phase_at, duration);
    switch (toy->phase) {
    case TOY_INHALE: return blend(GUIDE_LIGHT_MIN, LIGHT_MAX, age, duration);
    case TOY_HOLD: return LIGHT_MAX;
    case TOY_EXHALE: return blend(LIGHT_MAX, GUIDE_LIGHT_MIN, age, duration);
    case TOY_REST:
    case TOY_COMPLETE: return GUIDE_LIGHT_MIN;
    case TOY_CALIBRATE: return toy->calibration_brightness;
    case TOY_IDLE:
        if (reminder_active(toy, now)) {
            const uint32_t elapsed = now - toy->reminder_at;
            return elapsed % REMINDER_PERIOD_MS < REMINDER_ON_MS ? LIGHT_MAX : 0;
        }
        if (toy->feed_waiting) {
            const uint32_t pulse = (now - toy->feed_wait_at) % 2000;
            return blend(20, 12, pulse <= 1000 ? pulse : 2000 - pulse, 1000);
        }
        if (TOY_V7_CONTROLS) {
            return POCKET_IDLE_LIGHT;
        }
        if (toy->emotion_pulse && now - toy->emotion_pulse_at < BREATH_LIGHT_PERIOD_MS) {
            return breath_light(now - toy->emotion_pulse_at, GUIDE_LIGHT_MIN, LIGHT_MAX);
        }
        if (toy->squeeze_light_suppressed) {
            return 0;
        }
        if (toy->squeeze) {
            return SQUEEZE_LIGHT_LEVEL;
        }
        return toy->release_squeeze ? blend(SQUEEZE_LIGHT_LEVEL, 0, squeeze_release_age(toy, now),
                                             SQUEEZE_RELEASE_MS) : 0;
    }
    return 0;
}

uint16_t toy_remaining(const toy_t *toy, uint32_t now)
{
    const uint16_t duration = phase_duration(toy);
    return duration - min_u32(now - toy->phase_at, duration);
}

bsp_outputs_t toy_outputs(const toy_t *toy, uint32_t now)
{
    const bool motor = motor_on(toy);
    if (toy->capturing) {
        if (TOY_V7_CONTROLS) {
            const uint8_t light = breath_light(now - toy->capture_started_at, POCKET_IDLE_LIGHT, POCKET_RECORD_MAX);
            return (bsp_outputs_t){255, 255, 255, light, 100, motor};
        }
        const toy_rgb_t color = toy->recording_color;
        const uint8_t light = (toy->recording_brightness_q8 + RECORD_FILTER_SCALE / 2) / RECORD_FILTER_SCALE;
        return (bsp_outputs_t){color.channel[0], color.channel[1], color.channel[2], light, 100, motor};
    }
    const uint32_t release_age = squeeze_release_age(toy, now);
    const uint8_t grip = toy->squeeze ? toy->squeeze :
        blend(toy->release_squeeze, 0, release_age, SQUEEZE_RELEASE_MS);
    const toy_rgb_t color = TOY_V7_CONTROLS && toy->phase == TOY_CALIBRATE ?
        toy->calibration_color : toy_light_color(toy, now);
    const uint8_t halo = blend(30, 100, grip, 100);
    return (bsp_outputs_t){color.channel[0], color.channel[1], color.channel[2], brightness(toy, now), halo, motor};
}
