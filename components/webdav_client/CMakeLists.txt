idf_component_register(SRCS "webdav_client.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_state board config_store esp_http_client esp_timer file_state mbedtls sd_card wifi_manager)
