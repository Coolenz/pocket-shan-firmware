idf_component_register(SRCS "toy_ws2812.c" INCLUDE_DIRS "include"
                       REQUIRES esp_driver_rmt PRIV_REQUIRES esp_driver_gpio soc)
