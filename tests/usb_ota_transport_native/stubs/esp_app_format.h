#pragma once

#include <stdint.h>

enum {
    ESP_IMAGE_HEADER_MAGIC = 0xe9,
    ESP_CHIP_ID_ESP32S3 = 0x0009,
    ESP_IMAGE_MAX_SEGMENTS = 16,
};

typedef struct {
    uint8_t magic, segment_count, prefix[10];
    uint16_t chip_id;
    uint8_t suffix[9], hash_appended;
} esp_image_header_t;

typedef struct {
    uint32_t load_addr, data_len;
} esp_image_segment_header_t;

_Static_assert(sizeof(esp_image_header_t) == 24 && sizeof(esp_image_segment_header_t) == 8, "ESP image header sizes");
