idf_component_register(SRCS "wifi_manager.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_state board config_store esp_event esp_netif esp_timer esp_wifi freertos lwip rtc_pcf8563)
