#include "app.h"
#include "bsp.h"
#include "bsp_audio.h"
#include "esp_err.h"
#include "usb_ota.h"

static const usb_ota_pcm_source_t microphone = {
    .sample_rate = BSP_MIC_SAMPLE_RATE,
    .sample_bytes = BSP_MIC_SAMPLE_BYTES,
    .begin = bsp_mic_record_begin,
    .read = bsp_mic_record_read,
    .end = bsp_mic_record_end,
};

void app_main(void)
{
    ESP_ERROR_CHECK(bsp_init());
    ESP_ERROR_CHECK(app_start());
    usb_ota_set_pcm_source(&microphone);
    ESP_ERROR_CHECK(usb_ota_start());
}
