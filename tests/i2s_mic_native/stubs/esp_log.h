#pragma once

void mic_test_warn(const char *tag, const char *format, ...);
#define ESP_LOGW(...) mic_test_warn(__VA_ARGS__)
