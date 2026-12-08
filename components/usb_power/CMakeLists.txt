idf_component_register(SRCS "usb_power.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_state board config_store driver freertos i2s_audio)
