idf_component_register(SRCS "battery_adc.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_state board esp_adc esp_timer driver freertos)
