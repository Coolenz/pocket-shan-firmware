#pragma once

void test_usb_log(const char *tag, const char *format, ...);
#define ESP_LOGI(...) test_usb_log(__VA_ARGS__)
#define ESP_LOGW(...) test_usb_log(__VA_ARGS__)
#define ESP_LOGE(...) test_usb_log(__VA_ARGS__)
