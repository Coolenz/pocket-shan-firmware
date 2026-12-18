#pragma once

#include "bsp.h"

typedef enum {
    TOY_IDLE, TOY_CALIBRATE, TOY_INHALE, TOY_HOLD, TOY_EXHALE,
    TOY_COMPLETE = 5, TOY_REST = 6,
} toy_phase_t;

typedef enum {
    TOY_GUIDE_426 = 0, TOY_GUIDE_46 = 1, TOY_GUIDE_BOX = 2, TOY_GUIDE_COUNT,
    TOY_GUIDE_CUSTOM = 255, // No matching preset in the original guide and history packets.
} toy_guide_preset_t;

typedef enum { GUIDE_CONTINUOUS, GUIDE_THREE_ROUNDS, GUIDE_NOSE } toy_guide_mode_t;

typedef enum {
    TOY_FLOW_NONE = 0, TOY_FLOW_PRESSURE = 1, TOY_FLOW_DIGITAL = 2, TOY_FLOW_MIC = 3,
} toy_flow_source_t;

typedef enum { TOY_ANXIOUS, TOY_HAPPY, TOY_CALM, TOY_TIRED, TOY_EMOTION_COUNT } toy_emotion_t;
typedef enum { TOY_MOOD_HAPTIC_NONE, TOY_MOOD_HAPTIC_COALESCED, TOY_MOOD_HAPTIC_DEFERRED } toy_mood_haptic_t;

typedef struct { uint8_t channel[3]; } toy_rgb_t;
typedef enum { LAMP_AUTO, LAMP_SOLID, LAMP_RAINBOW, LAMP_OFF } lamp_mode_t;

typedef struct {
    uint8_t normal, standby, minimum, maximum;
    uint8_t inhale_s, hold_s, exhale_s;
} toy_preferences_t;

typedef struct {
    toy_preferences_t preferences;
    toy_rgb_t palette[TOY_EMOTION_COUNT];
} toy_settings_t;

typedef struct {
    uint32_t count;
    uint32_t completed_at;
    bool valid;
    int16_t peak;
    bool peak_valid;
    toy_guide_preset_t preset;
} toy_breath_t;

typedef struct {
    toy_phase_t phase;
    toy_settings_t settings;
    uint16_t inhale_ms, hold_ms, exhale_ms, rest_ms;
    toy_guide_preset_t guide_preset;
    toy_guide_mode_t guide_mode;
    uint32_t phase_at, nose_started_at;
    uint32_t activity_at;
    uint32_t count;
    uint8_t calibration_brightness;
    toy_rgb_t calibration_color;
    int32_t calibration_sum;
    uint16_t calibration_count;
    uint32_t calibration_sample_ms;
    int16_t baseline, pressure, peak;
    bool pressure_valid, peak_valid;
    uint32_t flow_at, flow_sample_ms, flow_mic_start_sequence;
    toy_flow_source_t flow_source;
    bool flow_active, breath_valid;
    bool digital_airflow_armed;  // Requires an observed inactive level before the next digital qualification.
    uint32_t mic_airflow_sequence, mic_airflow_epoch, mic_airflow_at, mic_airflow_calibration_sum;
    uint16_t mic_airflow_calibration_count, mic_airflow_threshold;
    bool mic_airflow_seen, mic_airflow_calibrated, mic_airflow_active;

    toy_emotion_t emotion;
    int16_t valence;
    uint16_t arousal;
    toy_rgb_t color_from, color_target;
    uint32_t color_at;
    lamp_mode_t lamp_mode;
    uint8_t lamp_level, sensitivity;
    uint32_t lamp_at, fade_at;
    uint8_t fade_level;
    bool emotion_pulse;
    uint32_t emotion_pulse_at;
    uint8_t squeeze;
    bool squeeze_light_suppressed;
    uint32_t release_at;
    uint8_t release_squeeze;

    bool reminder, remind_pending;
    uint32_t reminder_at;
    bool feed_waiting;
    uint32_t feed_wait_at;
    bool recording, capturing;
    uint32_t capture_started_at;
    toy_rgb_t recording_color;
    uint16_t recording_brightness_q8;
    uint32_t recording_level_q8;
    toy_mood_haptic_t pending_mood_haptic;
    uint16_t haptics[24];
    uint8_t haptic_head, haptic_count;
    uint32_t haptic_at;
} toy_t;

bool toy_lamp_set(toy_t *toy, lamp_mode_t mode, toy_rgb_t color, uint8_t level, uint8_t sensitivity, uint32_t now);
void toy_init(toy_t *toy, uint32_t now);
bool toy_start(toy_t *toy, uint32_t now);
bool toy_start_nose_guide(toy_t *toy, uint32_t now);
bool toy_preferences_valid(const toy_preferences_t *preferences);
bool toy_start_preset(toy_t *toy, toy_guide_preset_t preset, uint32_t now);
bool toy_start_three_rounds(toy_t *toy, toy_guide_preset_t preset, uint32_t now);
// Returns true when the current exhale reached its deadline before stopping. The latest input may be null.
bool toy_stop(toy_t *toy, const bsp_inputs_t *input, uint32_t now, toy_breath_t *breath);
void toy_emotion(toy_t *toy, toy_emotion_t emotion, uint32_t now);
// Returns true when a valid profile changes. Valence is -1000 to 1000 and arousal is 0 to 1000.
bool toy_set_emotion_profile(toy_t *toy, toy_emotion_t emotion, int16_t valence, uint16_t arousal, toy_rgb_t color,
                             uint32_t now);
void toy_remind(toy_t *toy);
bool toy_feed_wait(toy_t *toy, bool waiting, uint32_t now);
bool toy_feed_wait_active(const toy_t *toy, uint32_t now);
void toy_feed_result(toy_t *toy, toy_emotion_t emotion, uint32_t now);
void toy_set_recording(toy_t *toy, bool busy, bool capturing, uint32_t now);
void toy_update_recording_light(toy_t *toy, uint16_t pcm_level);
bool toy_step(toy_t *toy, const bsp_inputs_t *input, uint32_t now, toy_breath_t *breath);
bool toy_update_standby(toy_t *toy, uint32_t now, bool interaction);
toy_rgb_t toy_light_color(const toy_t *toy, uint32_t now);
bsp_outputs_t toy_outputs(const toy_t *toy, uint32_t now);
uint16_t toy_remaining(const toy_t *toy, uint32_t now);
uint16_t toy_nose_seconds_left(const toy_t *toy, uint32_t now);
