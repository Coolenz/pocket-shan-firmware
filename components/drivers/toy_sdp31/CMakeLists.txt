idf_component_register(SRCS "toy_sdp31.c" INCLUDE_DIRS "include"
                       REQUIRES esp_driver_i2c PRIV_REQUIRES esp_rom esp_timer)
