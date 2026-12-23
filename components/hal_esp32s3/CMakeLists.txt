set(CN_HAL_SRCS "src/hal_esp32s3.c")
idf_component_register(SRCS ${CN_HAL_SRCS}
                       INCLUDE_DIRS "include"
                       REQUIRES safety_core
                       PRIV_REQUIRES esp_driver_twai esp_driver_gpio esp_driver_uart esp_adc esp_timer esp_hw_support
                                     esp_system nvs_flash log freertos esp_rom hal soc)
