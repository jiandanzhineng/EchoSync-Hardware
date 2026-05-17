idf_component_register(SRCS "web_server.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_state ble_config board config_store esp_http_server esp_timer heap sd_card status_led webdav_client wifi_manager)
