#pragma once

void test_power_warning(const char *tag, const char *format, ...);

#define ESP_LOGW(...) test_power_warning(__VA_ARGS__)
