if(CONFIG_TOY_BSP_USE_MOCK)
    set(board_source "bsp_mock.c")
else()
    set(board_source "bsp_real.c")
endif()

idf_component_register(SRCS "${board_source}" INCLUDE_DIRS "include"
                       PRIV_REQUIRES nvs_flash esp_driver_gpio esp_timer
                                     toy_hw_mock toy_gpio_input toy_i2s_mic)
