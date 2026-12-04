#pragma once

void test_sdp31_log(const char *tag, const char *format, ...);
#define ESP_LOGW(...) test_sdp31_log(__VA_ARGS__)
#define ESP_LOGI(...) test_sdp31_log(__VA_ARGS__)
