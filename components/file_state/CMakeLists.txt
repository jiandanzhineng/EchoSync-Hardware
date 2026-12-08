idf_component_register(SRCS "file_state.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_state board freertos rtc_pcf8563 sd_card
                    PRIV_REQUIRES recording_format)
