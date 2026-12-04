idf_component_register(SRCS "audio_store.c" INCLUDE_DIRS "include"
                       PRIV_REQUIRES bsp esp_partition mbedtls nvs_flash spiffs espressif__esp_audio_codec espressif__esp_muxer)
