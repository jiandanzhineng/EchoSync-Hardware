idf_component_register(SRCS "ble_config.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_state board bt config_store freertos rtc_pcf8563 status_led webdav_client wifi_manager)
