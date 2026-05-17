idf_component_register(SRCS "status_led.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_state board driver freertos)
