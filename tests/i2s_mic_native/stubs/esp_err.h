#pragma once

typedef int esp_err_t;
enum {
    ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_NO_MEM = 0x101, ESP_ERR_INVALID_STATE = 0x103,
    ESP_ERR_INVALID_SIZE, ESP_ERR_INVALID_RESPONSE, ESP_ERR_TIMEOUT,
};

const char *esp_err_to_name(esp_err_t error);
