set(CN_MAIN_SRCS "main.c" "ota_glue.c")
set(CN_MAIN_REQ safety_core mock_can hal_esp32s3 ble_gatt cn_codec cn_ota)
set(CN_MAIN_PRIV esp_system esp_timer freertos log esp_driver_gpio app_update esp_partition nvs_flash)
set(CN_SCN_FILES "")
# Component REQUIRES are resolved BEFORE the project configuration exists (CONFIG_* is not a usable CMake variable in that
# early pass; this is a general ESP-IDF limitation, not specific to one option), so every option that adds or removes a
# REQUIRES entry must be read from the raw sdkconfig file of this build instead of the CONFIG_* variable (the CN_WEB_UI
# case below already did this; CONFIG_CARNAV_REAL_POLLING did not, and nothing had ever exercised that path before
# CARNAV_PINS_VERIFIED was first set: 2026-12-02, real_dtab.c / cn_poller.h failed to be found at all).
idf_build_get_property(cn_sdkconfig SDKCONFIG)
if(cn_sdkconfig AND EXISTS "${cn_sdkconfig}")
    file(STRINGS "${cn_sdkconfig}" cn_realpoll_line REGEX "^CONFIG_CARNAV_REAL_POLLING=y$")
endif()
if(CONFIG_CARNAV_MOCK_CAN)
    list(APPEND CN_MAIN_SRCS "poller.c")
    file(GLOB CN_SCN_FILES ${CMAKE_CURRENT_LIST_DIR}/../protocol/scenarios/*.csv)
endif()
if(cn_realpoll_line)
    # real polling: the poller component and the (TBM until CARNAV_PINS_VERIFIED, see board_config.h) real DID table;
    # never the mock table of cn_poller
    list(APPEND CN_MAIN_SRCS "real_dtab.c")
    list(APPEND CN_MAIN_REQ cn_poller)
endif()
# Adapter web UI (OTA_WEB_DESIGN.md, Kconfig CARNAV_WEB_UI, default y since 2026-12-03; a fresh build directory needs ONE
# "idf.py reconfigure" after set-target, because this reads the sdkconfig file). Off: no WiFi / lwIP / httpd component is even built.
set(CN_WEB_UI OFF)
if(cn_sdkconfig AND EXISTS "${cn_sdkconfig}")
    file(STRINGS "${cn_sdkconfig}" cn_web_line REGEX "^CONFIG_CARNAV_WEB_UI=y$")
    if(cn_web_line)
        set(CN_WEB_UI ON)
    endif()
endif()
if(CN_WEB_UI)
    list(APPEND CN_MAIN_SRCS "ota_web.c")
    list(APPEND CN_MAIN_REQ cn_web)
    list(APPEND CN_MAIN_PRIV esp_wifi esp_netif esp_event esp_http_server)
endif()

idf_component_register(SRCS ${CN_MAIN_SRCS}
                       INCLUDE_DIRS "."
                       REQUIRES ${CN_MAIN_REQ}
                       PRIV_REQUIRES ${CN_MAIN_PRIV}
                       EMBED_TXTFILES ${CN_SCN_FILES})
