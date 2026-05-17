idf_component_register(SRCS "sd_card.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_state board driver fatfs freertos sdmmc)
