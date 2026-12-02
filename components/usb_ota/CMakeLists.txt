idf_component_register(SRCS "usb_ota.c" INCLUDE_DIRS "include"
                       PRIV_REQUIRES app_update esp_app_format esp_driver_usb_serial_jtag mbedtls)
