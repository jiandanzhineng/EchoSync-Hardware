idf_component_register(SRCS "i2s_audio.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_state board driver file_state freertos sd_card wifi_manager config_store voice_gate)
