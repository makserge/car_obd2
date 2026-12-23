# INV-11: this component must not require any CAN-side component (see scripts/check_ble_deps.sh).
idf_component_register(SRCS "src/ble_gatt.c"
                       INCLUDE_DIRS "include"
                       REQUIRES cn_codec
                       PRIV_REQUIRES bt nvs_flash esp_timer esp_hw_support freertos log)
