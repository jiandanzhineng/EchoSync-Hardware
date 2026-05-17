idf_component_register(SRCS "app_state.c"
                    INCLUDE_DIRS "include"
                    REQUIRES board config_store esp_hw_support esp_psram spi_flash)
