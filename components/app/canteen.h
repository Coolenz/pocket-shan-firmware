#pragma once

#include <stddef.h>
#include <stdint.h>

typedef enum { CANTEEN_NONE, CANTEEN_WAIT, CANTEEN_EMOTION, CANTEEN_CANCEL } canteen_command_t;
canteen_command_t canteen_parse(const uint8_t *text, size_t count, uint8_t *emotion);
