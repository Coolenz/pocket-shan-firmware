idf_component_register(SRCS "toy_drv2605l.c" INCLUDE_DIRS "include"
                       REQUIRES esp_driver_i2c esp_timer PRIV_REQUIRES esp_driver_gpio esp_rom freertos)
