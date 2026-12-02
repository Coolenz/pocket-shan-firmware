#pragma once

#include "bsp.h"

typedef enum {
    TOY_IDLE, TOY_CALIBRATE, TOY_INHALE, TOY_HOLD, TOY_EXHALE, TOY_COMPLETE,
} toy_phase_t;

typedef enum { TOY_ANXIOUS, TOY_HAPPY, TOY_CALM, TOY_TIRED, TOY_EMOTION_COUNT } toy_emotion_t;

typedef struct { uint8_t channel[3]; } toy_rgb_t;

typedef struct {
    uint8_t count;
    bool valid;
    int16_t peak;
} toy_breath_t;

typedef struct {
    toy_phase_t phase;
    uint32_t phase_at, last_tick;
    uint8_t count;
    int32_t calibration_sum;
    uint16_t calibration_count;
    int16_t baseline, pressure, peak;
    uint32_t no_flow_ms, flow_at;
    bool flow_active, breath_valid;

    toy_emotion_t emotion;
    toy_rgb_t color_from;
    uint32_t color_at;
    uint8_t squeeze;
    uint32_t release_at;
    uint8_t release_squeeze;

    bool reminder, remind_pending;
    uint32_t reminder_at;
    uint16_t haptics[24];
    uint8_t haptic_head, haptic_count;
    uint32_t haptic_at;
} toy_t;

void toy_init(toy_t *toy, uint32_t now);
void toy_start(toy_t *toy, uint32_t now);
void toy_stop(toy_t *toy, uint32_t now);
void toy_emotion(toy_t *toy, toy_emotion_t emotion, uint32_t now);
void toy_remind(toy_t *toy);
bool toy_step(toy_t *toy, const bsp_inputs_t *input, uint32_t now, toy_breath_t *breath);
bsp_outputs_t toy_outputs(const toy_t *toy, uint32_t now);
uint16_t toy_remaining(const toy_t *toy, uint32_t now);
