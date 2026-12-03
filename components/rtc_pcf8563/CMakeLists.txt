idf_component_register(SRCS "rtc_pcf8563.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_state board driver esp_timer pcf8563 freertos)
