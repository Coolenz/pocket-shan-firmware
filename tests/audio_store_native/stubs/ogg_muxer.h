#pragma once

#include <stdint.h>

typedef void *esp_muxer_handle_t;
typedef int esp_muxer_err_t;
enum { ESP_MUXER_ERR_OK = 0, ESP_MUXER_ERR_WRITE_DATA = -2, ESP_MUXER_TYPE_OGG = 1, ESP_MUXER_ADEC_OPUS = 2 };

typedef struct {
    uint8_t *data;
    uint32_t size;
} esp_muxer_data_info_t;

typedef int (*muxer_data_callback)(esp_muxer_data_info_t *data, void *context);

typedef struct {
    unsigned muxer_type, slice_duration;
    muxer_data_callback data_cb;
    void *ctx;
} esp_muxer_config_t;

typedef struct {
    esp_muxer_config_t base_config;
    unsigned page_cache_size;
} ogg_muxer_config_t;

typedef struct {
    unsigned codec, channel, bits_per_sample, sample_rate, min_packet_duration;
    void *codec_spec_info;
    uint32_t spec_info_len;
} esp_muxer_audio_stream_info_t;

typedef struct {
    uint8_t *data;
    uint32_t len, pts;
} esp_muxer_audio_packet_t;

esp_muxer_err_t ogg_muxer_register(void);
esp_muxer_handle_t esp_muxer_open(esp_muxer_config_t *config, uint32_t size);
esp_muxer_err_t esp_muxer_add_audio_stream(esp_muxer_handle_t handle, esp_muxer_audio_stream_info_t *info, int *index);
esp_muxer_err_t esp_muxer_add_audio_packet(esp_muxer_handle_t handle, int index, esp_muxer_audio_packet_t *packet);
esp_muxer_err_t esp_muxer_close(esp_muxer_handle_t handle);
