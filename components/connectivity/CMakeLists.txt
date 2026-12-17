idf_component_register(SRCS "connectivity_ble.c" "ble_advertising.c" "canteen_ble.c" INCLUDE_DIRS "include"
                       PRIV_REQUIRES bt esp_wifi esp_event esp_netif esp_hw_support esp_timer)
