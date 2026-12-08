idf_component_register(SRCS "ble_config.c" "echo_ble_ota.c"
                    INCLUDE_DIRS "include"
                    PRIV_REQUIRES app_update driver esp_app_format esp_rom i2s_audio mbedtls
                    REQUIRES app_state board bt config_store esp_timer freertos rtc_pcf8563 status_led webdav_client wifi_manager)
