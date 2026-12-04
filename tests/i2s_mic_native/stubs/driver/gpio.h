#pragma once

#include "esp_err.h"

#define GPIO_PULLDOWN_ONLY 1
esp_err_t gpio_set_pull_mode(int pin, int mode);
