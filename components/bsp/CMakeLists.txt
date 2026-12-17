if(CONFIG_TOY_BSP_USE_MOCK)
    set(board_source "bsp_mock.c")
else()
    set(board_source "bsp_real.c" "bsp_sdp31.c" "bsp_light.c" "bsp_power.c" "bsp_fsr.c")
endif()

# ESP-IDF expands dependencies before Kconfig selects the BSP source.
idf_component_register(SRCS ${board_source} INCLUDE_DIRS "include"
                       PRIV_REQUIRES nvs_flash esp_adc esp_driver_gpio esp_driver_i2c esp_pm esp_timer
                                     esp_driver_usb_serial_jtag esp_hw_support
                                     toy_gpio_input toy_i2s_mic toy_ws2812 toy_vibration toy_drv2605l toy_fsr
                                     toy_sdp31 toy_battery toy_hw_mock toy_mock_mic)
