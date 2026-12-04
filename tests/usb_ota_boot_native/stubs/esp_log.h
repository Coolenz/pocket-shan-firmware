#pragma once

void test_ota_log(const char *tag, const char *format, ...);

#define ESP_LOGE(...) test_ota_log(__VA_ARGS__)
#define ESP_LOGW(...) test_ota_log(__VA_ARGS__)
