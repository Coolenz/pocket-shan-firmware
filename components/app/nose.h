#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum { NOSE_NO_CLICK, NOSE_SINGLE_CLICK, NOSE_DOUBLE_CLICK } nose_click_t;
typedef enum { NOSE_IDLE, NOSE_GUIDING, NOSE_RECORDING } nose_mode_t;

typedef struct {
    uint32_t first_at;
    nose_mode_t mode;
    bool pending;
    bool consumed;
} nose_t;

void nose_set_mode(nose_t *nose, nose_mode_t mode);
void nose_set_mode_after_input(nose_t *nose, nose_mode_t mode, nose_click_t click);
void nose_cancel_guide_click(nose_t *nose);
void nose_consume_press(nose_t *nose, uint32_t now);
nose_click_t nose_click(nose_t *nose, bool pressed, uint32_t now);
