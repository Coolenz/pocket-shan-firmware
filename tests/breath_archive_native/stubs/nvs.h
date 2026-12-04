#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

enum { ESP_ERR_NVS_NOT_FOUND = 0x1102, ESP_ERR_NVS_REMOVE_FAILED = 0x1108, ESP_ERR_NVS_INVALID_LENGTH = 0x110c };
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
typedef uint32_t nvs_handle_t;

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *value, size_t *length);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length);
esp_err_t nvs_commit(nvs_handle_t handle);
void nvs_close(nvs_handle_t handle);
