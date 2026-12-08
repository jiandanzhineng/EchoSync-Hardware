idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS "."
                    REQUIRES app_update app_state battery_adc ble_config board config_store esp_hw_support file_state i2s_audio rtc_pcf8563 sd_card status_led usb_power webdav_client web_server wifi_manager)
