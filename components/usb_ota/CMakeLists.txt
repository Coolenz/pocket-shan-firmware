idf_component_register(SRCS "usb_ota.c" "startup.c" INCLUDE_DIRS "include"
                       PRIV_REQUIRES app_update bootloader_support esp_app_format esp_driver_usb_serial_jtag
                                     esp_partition log mbedtls)
