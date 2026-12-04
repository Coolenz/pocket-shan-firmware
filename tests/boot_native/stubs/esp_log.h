#pragma once

void test_esp_log_error(const char *tag, const char *format, ...);

#define ESP_LOGE(tag, ...) test_esp_log_error(tag, __VA_ARGS__)
