#include "toy.h"
#include "interaction_profile.h"

#include <limits.h>
#include <stddef.h>
#include <string.h>

enum { FLOW_THRESHOLD_PA = 20, FLOW_VALID_MS = 500, FLOW_SAMPLE_GAP_MS = 80,
       FEED_TIMEOUT_MS = 15000, STANDBY_MS = TOY_V7_CONTROLS ? 10000 : 60000,
       GUIDE_CALIBRATION_MS = 2000, GUIDE_INHALE_MS = 4000,
       GUIDE_FINITE_ROUNDS = 3, GUIDE_NOSE_MS = CANTEEN_V12 ? 300000 : 90000, GUIDE_COMPLETE_MS = 3000 };
enum { MIC_CALIBRATION_MIN_WINDOWS = 20, MIC_CALIBRATION_MAX_WINDOWS = 100,
       MIC_AIRFLOW_MIN_THRESHOLD = 80, MIC_AIRFLOW_BASELINE_GAIN = 3, MIC_AIRFLOW_MARGIN = 24,
       MIC_AIRFLOW_LOW_PERCENT = 30, MIC_AIRFLOW_WINDOW_MS = 20, MIC_AIRFLOW_FRESH_MS = 60,
       MIC_AIRFLOW_SETTLE_MS = 240 };
enum { HAPTIC_SHORT_MS = 100, HAPTIC_LONG_MS = 200, HAPTIC_GAP_MS = 80 };
enum { REMINDER_ON_MS = TOY_V7_CONTROLS ? 2000 : 500, REMINDER_PERIOD_MS = 2 * REMINDER_ON_MS,
       REMINDER_DURATION_MS = 4000 };
enum { BREATH_LIGHT_RISE_MS = 1000, BREATH_LIGHT_PERIOD_MS = 2 * BREATH_LIGHT_RISE_MS };
enum { GUIDE_LIGHT_MIN = CANTEEN_V12 ? 10 : TOY_V7_CONTROLS ? 20 : 0, LIGHT_MAX = 100,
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
    case TOY_INHALE: return toy->inhale_ms;
    case TOY_HOLD: return toy->hold_ms;
    case TOY_EXHALE: return toy->exhale_ms;
    case TOY_REST: return toy->rest_ms;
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

static uint8_t guide_light(uint8_t from, uint8_t to, uint32_t age, uint32_t duration)
{
    if (!TOY_V7_CONTROLS) return blend(from, to, age, duration);
    // Smoothstep in Q10. Ease into and out of each turn without overshooting either limit.
    const uint32_t t = age * 1024 / duration;
    const uint32_t weight = t * t * (3072 - 2 * t) >> 20;
    return (from * (1024 - weight) + to * weight + 512) / 1024;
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
    if (TOY_V7_CONTROLS) return color;
    // Keep the PRD RGB on the wire. Tune the matching palette color for the LEDs.
    return same_color(color, emotion_defaults[emotion].color) ? emotion_defaults[emotion].light : color;
}

toy_rgb_t toy_light_color(const toy_t *toy, uint32_t now)
{
    toy_rgb_t color;
    if (toy->lamp_mode == LAMP_RAINBOW) {
        const uint32_t pos = (now - toy->lamp_at) % 6000;
        static const uint8_t wheel[7][3] = {
            {255,0,0}, {255,255,0}, {0,255,0}, {0,255,255}, {0,0,255}, {255,0,255}, {255,0,0}
        };
        for (unsigned i = 0; i < 3; ++i)
            color.channel[i] = blend(wheel[pos/1000][i], wheel[pos/1000+1][i], pos%1000, 1000);
        return color;
    }
    const toy_rgb_t target = light_color_target(toy->emotion, toy->color_target);
    const uint32_t fade = CANTEEN_V12 ? 300 : 1000;
    const uint32_t age = min_u32(now - toy->color_at, fade);
    for (size_t i = 0; i < 3; ++i) {
        color.channel[i] = blend(toy->color_from.channel[i], target.channel[i], age, fade);
    }
    return color;
}

bool toy_lamp_set(toy_t *toy, lamp_mode_t mode, toy_rgb_t color, uint8_t level, uint8_t sensitivity, uint32_t now)
{
    if (!CANTEEN_V12 || (unsigned)mode > LAMP_OFF || level > 100 || sensitivity > 2 ||
        toy->phase != TOY_IDLE || toy->recording || toy->feed_waiting) return false;
    toy->color_from = toy_light_color(toy, now);
    toy->color_target = mode == LAMP_SOLID ? color : toy->settings.palette[toy->emotion];
    toy->color_at = now;
    toy->lamp_at = now;
    toy->fade_level = 0;
    toy->lamp_mode = mode;
    toy->lamp_level = level;
    toy->sensitivity = sensitivity;
    toy->emotion_pulse = false;
    return true;
}

// The nose owns the light until the gesture finishes. Never resume an old preview.
static void take_lamp(toy_t *toy, uint32_t now)
{
    if (!CANTEEN_V12) return;
    if (toy->lamp_mode == LAMP_RAINBOW) toy->color_target = toy_light_color(toy, now);
    if (same_color(toy->color_target, (toy_rgb_t){{0,0,0}}))
        toy->color_target = emotion_defaults[TOY_CALM].color;
    toy->fade_level = 0;
    toy->color_from = toy->color_target;
    toy->lamp_mode = LAMP_AUTO;
    toy->emotion_pulse = false;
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
    if (toy->pending_mood_haptic == TOY_MOOD_HAPTIC_COALESCED) {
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
    *toy = (toy_t){ .lamp_level = 75, .sensitivity = 1, .guide_preset = TOY_GUIDE_426, .emotion = TOY_CALM,
                    .settings.preferences = {POCKET_IDLE_LIGHT, 5, GUIDE_LIGHT_MIN, LIGHT_MAX, 4, 2, 6},
                    .inhale_ms = GUIDE_INHALE_MS, .hold_ms = 2000, .exhale_ms = 6000,
                    .valence = emotion_defaults[TOY_CALM].valence, .arousal = emotion_defaults[TOY_CALM].arousal,
                    .color_from = emotion_defaults[TOY_CALM].light, .color_target = emotion_defaults[TOY_CALM].color,
                    .color_at = now, .phase_at = now, .activity_at = now };
    for (unsigned i = 0; i < TOY_EMOTION_COUNT; ++i) {
        toy->settings.palette[i] = emotion_defaults[i].light;
    }
    if (TOY_V7_CONTROLS) toy->color_target = toy->color_from;
}

bool toy_preferences_valid(const toy_preferences_t *p)
{
    return p->normal <= 100 && p->standby <= 100 && p->minimum < p->maximum && p->maximum <= 100 &&
           p->inhale_s >= 1 && p->inhale_s <= 30 && p->hold_s <= 30 && p->exhale_s >= 1 && p->exhale_s <= 30;
}

static void enter(toy_t *toy, toy_phase_t phase, uint32_t at, uint32_t now)
{
    toy->phase = phase;
    toy->phase_at = at;
    toy->flow_source = TOY_FLOW_NONE;
    toy->mic_airflow_active = false;
    if (CANTEEN_V12 ? phase == TOY_INHALE :
        (phase == TOY_INHALE && (!TOY_V7_CONTROLS || toy->count)) || phase == TOY_HOLD || phase == TOY_EXHALE) {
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
    take_lamp(toy, now);
    toy->guide_preset = preset;
    toy->guide_mode = mode;
    toy->inhale_ms = GUIDE_INHALE_MS;
    toy->hold_ms = guide_timing[preset].hold_ms;
    toy->exhale_ms = guide_timing[preset].exhale_ms;
    toy->rest_ms = guide_timing[preset].rest_ms;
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
    toy->calibration_brightness = TOY_V7_CONTROLS ? toy->settings.preferences.normal : brightness(toy, now);
    toy->calibration_color = toy_light_color(toy, now);
    toy->emotion_pulse = false;
    toy->squeeze_light_suppressed = false;
    toy->reminder = false;
    if (TOY_V7_CONTROLS) {
        toy->remind_pending = false;
    }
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
    if (CANTEEN_V12) {
        if (!toy_start_preset(toy, TOY_GUIDE_426, now)) return false;
        toy->calibration_brightness = GUIDE_LIGHT_MIN;
    } else if (!toy_start(toy, now)) return false;
    toy->guide_mode = GUIDE_NOSE;
    toy->nose_started_at = now;
    return true;
}

bool toy_start(toy_t *toy, uint32_t now)
{
    if (!toy_start_preset(toy, TOY_GUIDE_426, now)) return false;
    // Freeze the clock for the whole exercise. Saving settings cannot skip a cue mid-phase.
    const toy_preferences_t *p = &toy->settings.preferences;
    toy->inhale_ms = p->inhale_s * 1000;
    toy->hold_ms = p->hold_s * 1000;
    toy->exhale_ms = p->exhale_s * 1000;
    // Distinguish custom cycles from 4-2-6 in the live report and the breath archive.
    toy->guide_preset = TOY_GUIDE_CUSTOM;
    for (unsigned i = 0; i < TOY_GUIDE_COUNT; ++i) {
        if (toy->inhale_ms == GUIDE_INHALE_MS && toy->hold_ms == guide_timing[i].hold_ms &&
            toy->exhale_ms == guide_timing[i].exhale_ms && toy->rest_ms == guide_timing[i].rest_ms) {
            toy->guide_preset = (toy_guide_preset_t)i;
            break;
        }
    }
    return true;
}

static uint32_t nose_remaining_ms(const toy_t *toy, uint32_t now)
{
    const uint32_t total = GUIDE_CALIBRATION_MS + GUIDE_NOSE_MS;
    return total - min_u32(now - toy->nose_started_at, total);
}

uint16_t toy_nose_seconds_left(const toy_t *toy, uint32_t now)
{
    if (toy->guide_mode != GUIDE_NOSE) return 0;
    // The timed cycles start once the initial calibration is complete.
    return (min_u32(nose_remaining_ms(toy, now), GUIDE_NOSE_MS) + 999) / 1000;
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
                            TOY_V7_CONTROLS ? toy->settings.palette[emotion] : emotion_defaults[emotion].color, now);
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
    // Leave V12's microphone and breathing cues undisturbed. The latest color still applies.
    if (TOY_V7_CONTROLS && (toy->recording || toy->phase != TOY_IDLE)) {
        return true;
    }
    if (toy->phase == TOY_CALIBRATE || toy->recording) {
        // These modes suppress emotion vibration through calibration or the entire recording operation.
        toy->pending_mood_haptic = TOY_MOOD_HAPTIC_DEFERRED;
        return true;
    }
    advance_haptics(toy, now);
    // V12 uses the single pending slot for rapid changes instead of queuing every pulse.
    if (!TOY_V7_CONTROLS && toy->phase == TOY_IDLE && toy->pending_mood_haptic != TOY_MOOD_HAPTIC_DEFERRED) {
        haptic(toy, now, HAPTIC_LONG_MS, false);
        return true;
    }
    if (toy->pending_mood_haptic == TOY_MOOD_HAPTIC_NONE) {
        toy->pending_mood_haptic = TOY_MOOD_HAPTIC_COALESCED;
    }
    play_pending_mood_haptic(toy, now);
    return true;
}

bool toy_feed_wait(toy_t *toy, bool waiting, uint32_t now)
{
    if (toy->lamp_mode != LAMP_AUTO) return false;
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
    if (CANTEEN_V12 && (toy->lamp_mode != LAMP_AUTO || toy->phase != TOY_IDLE || toy->recording)) return;
    toy_feed_wait(toy, false, now);
    toy_emotion(toy, emotion, now);
    if (CANTEEN_V12) {
        toy->fade_level = 0;
        toy->emotion_pulse = true;
        toy->emotion_pulse_at = now;
    }
}

static void fade_out(toy_t *toy, uint32_t now)
{
    if (!CANTEEN_V12) return;
    toy->fade_level = toy_outputs(toy, now).brightness;
    toy->fade_at = now;
}

void toy_set_recording(toy_t *toy, bool busy, bool capturing, uint32_t now)
{
    if (busy && !toy->recording) {
        take_lamp(toy, now);
        if (TOY_V7_CONTROLS) {
            clear_haptics(toy);
            toy->reminder = false;
            toy->remind_pending = false;
        }
        toy->feed_waiting = false;
        toy->emotion_pulse = false;
        toy->squeeze_light_suppressed = false;
        toy->recording_color = toy_light_color(toy, now);
    }
    toy->recording = busy;
    if (toy->capturing == capturing) {
        return;
    }
    if (!capturing) fade_out(toy, now);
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
    // Gain applies only to the meter, never to the stored audio.
    const uint32_t scaled = (uint32_t)pcm_level * (1u << toy->sensitivity) / 2;
    const uint32_t input = min_u32(scaled, RECORD_LEVEL_MAX) * RECORD_FILTER_SCALE;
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
    if (TOY_V7_CONTROLS && (toy->phase != TOY_IDLE || toy->recording || toy->feed_waiting)) {
        return;
    }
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
        // The opening cue may excite the microphone. Keep a provisional run but
        // don't publish activity until the motor and its settling interval are over.
        toy->mic_airflow_active = blowing && sample_ms - toy->phase_at >= MIC_AIRFLOW_SETTLE_MS;
    } else {
        toy->flow_source = TOY_FLOW_NONE;
    }
    if (toy->breath_valid) {
        return;
    }
    // V12 receives the completion time of each 20 ms window. A 500 ms
    // recording has 25 whole windows, with 24 intervals between their ends.
    const uint32_t required_span = TOY_V7_CONTROLS && toy->flow_source == TOY_FLOW_MIC ?
        FLOW_VALID_MS - MIC_AIRFLOW_WINDOW_MS : FLOW_VALID_MS;
    if (!blowing) {
        toy->flow_active = false;
    } else if (!toy->flow_active || previous_source != toy->flow_source ||
               sample_ms - toy->flow_sample_ms > FLOW_SAMPLE_GAP_MS) {
        toy->flow_active = true;
        toy->flow_at = sample_ms;
        if (toy->flow_source == TOY_FLOW_MIC) {
            toy->flow_mic_start_sequence = toy->mic_airflow_sequence;
        }
    } else if (sample_ms - toy->flow_at >= required_span &&
               (toy->flow_source != TOY_FLOW_MIC ||
                toy->mic_airflow_sequence - toy->flow_mic_start_sequence >= required_span / MIC_AIRFLOW_WINDOW_MS)) {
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
    const bool opening_cue = TOY_V7_CONTROLS && mic_age < MIC_AIRFLOW_SETTLE_MS;
    const bool settled = mic_age >= MIC_AIRFLOW_SETTLE_MS && !toy->haptic_count &&
                         (haptic_end > duration || mic_age >= haptic_end);
    const bool phase_mic = input->airflow_unavailable && toy->mic_airflow_calibrated &&
        (new_mic_window || toy->flow_source == TOY_FLOW_MIC) && mic_window_fresh(input, now) &&
        mic_age <= duration && (opening_cue || settled);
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
    fade_out(toy, now);
    toy->squeeze_light_suppressed = true;
    if (toy->phase == TOY_COMPLETE) {
        return_to_idle(toy, now);
        return false;
    }
    const uint16_t duration = phase_duration(toy);
    // A delayed manual stop must not count a breath that only finished after the session expired.
    const uint32_t cutoff = toy->guide_mode == GUIDE_NOSE && !nose_remaining_ms(toy, now) ?
                            toy->nose_started_at + GUIDE_CALIBRATION_MS + GUIDE_NOSE_MS : now;
    const bool completed = toy->phase == TOY_EXHALE && cutoff - toy->phase_at >= duration;
    const uint16_t leading_gap = motor_on(toy) ? HAPTIC_GAP_MS : 0;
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
    if (TOY_V7_CONTROLS) return completed;
    if (leading_gap) {
        // The odd queue position gives the two stop pulses a clean leading off interval.
        toy->haptic_head = 1;
        toy->haptic_count = 1;
        toy->haptic_at = now;
        toy->haptics[1] = leading_gap;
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
    // End at the selected deadline after calibration, even if the final cycle is incomplete.
    // Only a fully completed exhale counts, and there is no cue for a phantom next inhale.
    if (toy->guide_mode == GUIDE_NOSE && !nose_remaining_ms(toy, now)) {
        bool completed = toy_stop(toy, NULL, now, breath);
        if (CANTEEN_V12) haptic(toy, now, HAPTIC_SHORT_MS, true);
        return completed;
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
        enter(toy, toy->hold_ms ? TOY_HOLD : TOY_EXHALE, end, now);
        break;
    case TOY_HOLD:
        enter(toy, TOY_EXHALE, end, now);
        break;
    case TOY_EXHALE:
        complete_exhale(toy, breath);
        // V12 cues the next inhale once, even when both boundaries coincide.
        if (!TOY_V7_CONTROLS) haptic(toy, now, HAPTIC_SHORT_MS, false);
        if (toy->rest_ms) {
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
        // Include the sample supplied on the transition, even when this poll was delayed.
        sample_exhale_window(toy, input, now, phase_duration(toy), new_mic_window);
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
    if (now - toy->fade_at >= 300) toy->fade_level = 0;
    if (now - toy->emotion_pulse_at >= (CANTEEN_V12 ? 12000 : BREATH_LIGHT_PERIOD_MS)) {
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
    if (toy->lamp_mode == LAMP_SOLID || toy->lamp_mode == LAMP_RAINBOW || interaction || toy->phase != TOY_IDLE || toy->recording || toy->squeeze || toy->feed_waiting ||
        toy->reminder || toy->remind_pending || toy->haptic_count) {
        toy->activity_at = now;
    }
    return now - toy->activity_at >= STANDBY_MS;
}

static uint8_t brightness(const toy_t *toy, uint32_t now)
{
    const uint16_t duration = phase_duration(toy);
    const uint32_t age = min_u32(now - toy->phase_at, duration);
    const toy_preferences_t *p = &toy->settings.preferences;
    const bool nose = CANTEEN_V12 && toy->guide_mode == GUIDE_NOSE;
    const uint8_t low = nose ? GUIDE_LIGHT_MIN : p->minimum;
    const uint8_t high = nose ? LIGHT_MAX : p->maximum;
    switch (toy->phase) {
    case TOY_INHALE: return guide_light(low, high, age, duration);
    case TOY_HOLD: return high;
    case TOY_EXHALE: return guide_light(high, low, age, duration);
    case TOY_REST:
    case TOY_COMPLETE: return p->minimum;
    case TOY_CALIBRATE: return toy->calibration_brightness;
    case TOY_IDLE:
        if (toy->lamp_mode == LAMP_OFF) return 0;
        if (toy->lamp_mode != LAMP_AUTO) return toy->lamp_level;
        if (reminder_active(toy, now)) {
            const uint32_t elapsed = now - toy->reminder_at;
            return elapsed % REMINDER_PERIOD_MS < REMINDER_ON_MS ? LIGHT_MAX : 0;
        }
        if (toy->feed_waiting) {
            const uint32_t pulse = (now - toy->feed_wait_at) % 2000;
            return blend(20, 12, pulse <= 1000 ? pulse : 2000 - pulse, 1000);
        }
        if (TOY_V7_CONTROLS) {
            if (!CANTEEN_V12) return p->normal;
            if (!toy->emotion_pulse) return blend(toy->fade_level, 0, min_u32(now - toy->fade_at, 300), 300);
            uint32_t elapsed = now - toy->emotion_pulse_at;
            return elapsed <= 10000 ? p->normal : blend(p->normal, 0, min_u32(elapsed - 10000, 2000), 2000);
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
    const uint16_t left = duration - min_u32(now - toy->phase_at, duration);
    return toy->guide_mode == GUIDE_NOSE ? min_u32(left, nose_remaining_ms(toy, now)) : left;
}

bsp_outputs_t toy_outputs(const toy_t *toy, uint32_t now)
{
    const bool motor = motor_on(toy);
    if (toy->capturing) {
        if (TOY_V7_CONTROLS && !CANTEEN_V12) {
            const uint8_t light = breath_light(now - toy->capture_started_at, POCKET_IDLE_LIGHT, POCKET_RECORD_MAX);
            return (bsp_outputs_t){255, 255, 255, light, 100, motor};
        }
        const toy_rgb_t color = toy->recording_color;
        uint8_t light = (toy->recording_brightness_q8 + RECORD_FILTER_SCALE / 2) / RECORD_FILTER_SCALE;
        if (CANTEEN_V12) light = 10 + (light * 90 + 50) / 100;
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
