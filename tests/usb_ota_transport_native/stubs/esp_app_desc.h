#pragma once

#include <stdint.h>

#define ESP_APP_DESC_MAGIC_WORD UINT32_C(0xabcd5432)

typedef struct {
    uint32_t magic_word;
    uint8_t before_sha[140], app_elf_sha256[32], after_sha[80];
} esp_app_desc_t;

_Static_assert(sizeof(esp_app_desc_t) == 256, "ESP app descriptor size");

const esp_app_desc_t *esp_app_get_description(void);
