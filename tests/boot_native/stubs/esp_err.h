#pragma once

typedef int esp_err_t;

#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_TIMEOUT 0x107

const char *esp_err_to_name(esp_err_t error);
_Noreturn void test_esp_error_check_failed(esp_err_t error);

#define ESP_ERROR_CHECK(expression) do {                           \
    const esp_err_t test_check_result = (expression);              \
    if (test_check_result != ESP_OK) {                             \
        test_esp_error_check_failed(test_check_result);            \
    }                                                              \
} while (0)
