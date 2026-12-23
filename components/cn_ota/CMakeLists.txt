# Portable OTA core (no ESP-IDF API used inside): header/signature/hash checks, state machine, interlock decisions.
# It must not require any CAN-side component (scripts/check_ota.sh).
idf_component_register(SRCS "src/cn_ota.c" "src/cn_sha2.c" "src/cn_ed25519.c" "src/cn_ota_keys.c"
                       INCLUDE_DIRS "include")
