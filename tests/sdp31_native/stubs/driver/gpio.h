#pragma once

#define GPIO_PIN_COUNT 49
#define GPIO_IS_VALID_OUTPUT_GPIO(pin) ((pin) >= 0 && (pin) < GPIO_PIN_COUNT)
