# Portable web UI core (OTA_WEB_DESIGN.md): window / token rules, permanent-mode park hold, pages, JSON, log switches, upload adapter.
# No ESP-IDF API, no CAN-side dependency (scripts/check_web.sh). Built only when main requires it (CONFIG_CARNAV_WEB_UI).
set(CN_WEB_SRCS "src/cn_web_core.c" "src/cn_web_log.c" "src/cn_web_json.c" "src/cn_web_up.c" "src/cn_web_http.c" "src/cn_web_html.c")
idf_component_register(SRCS ${CN_WEB_SRCS}
                       INCLUDE_DIRS "include"
                       REQUIRES cn_codec cn_ota)
if(CONFIG_CARNAV_WEB_PERMANENT)
    # permanent web UI (Kconfig CARNAV_WEB_PERMANENT, default y with the web UI, OTA_WEB_DESIGN.md section 8): the ONLY place
    # CN_WEB_PERMANENT is defined. The portable core decides by the runtime flag cn_webwin_t.permanent; the macro selects the glue.
    target_compile_definitions(${COMPONENT_LIB} PUBLIC CN_WEB_PERMANENT=1)
endif()
