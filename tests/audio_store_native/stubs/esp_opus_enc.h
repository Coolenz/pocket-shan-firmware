#pragma once

#include <stdint.h>

typedef int esp_audio_err_t;
enum {
    ESP_AUDIO_ERR_OK = 0,
    ESP_AUDIO_ERR_MEM_LACK = -2,
    ESP_OPUS_ENC_FRAME_DURATION_20_MS = 20,
    ESP_OPUS_ENC_APPLICATION_AUDIO = 1,
};

typedef struct {
    int sample_rate, channel, bits_per_sample, bitrate, frame_duration, application_mode, complexity;
} esp_opus_enc_config_t;

typedef struct {
    const void *codec_spec_info;
    uint32_t spec_info_len;
} esp_audio_enc_info_t;

typedef struct {
    uint8_t *buffer;
    uint32_t len;
} esp_audio_enc_in_frame_t;

typedef struct {
    uint8_t *buffer;
    uint32_t len;
    uint32_t encoded_bytes;
} esp_audio_enc_out_frame_t;

esp_audio_err_t esp_opus_enc_open(void *config, uint32_t size, void **encoder);
esp_audio_err_t esp_opus_enc_get_info(void *encoder, esp_audio_enc_info_t *info);
esp_audio_err_t esp_opus_enc_get_frame_size(void *encoder, int *input, int *output);
esp_audio_err_t esp_opus_enc_process(void *encoder, esp_audio_enc_in_frame_t *input,
                                    esp_audio_enc_out_frame_t *output);
void esp_opus_enc_close(void *encoder);
