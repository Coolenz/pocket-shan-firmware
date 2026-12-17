#pragma once

#include "toy.h"

// The caller initializes defaults and reserves flash before writing.
esp_err_t preferences_load(toy_settings_t *settings);
esp_err_t preferences_save(const toy_settings_t *settings);
