idf_component_register(SRCS "app.c" "toy.c" "canteen.c" "nose.c" "clip_delete.c" "breath_history.c" "breath_archive.c"
                            "led_settings.c" "preferences.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES audio_store bsp connectivity esp_hw_support esp_system esp_timer nvs_flash)
