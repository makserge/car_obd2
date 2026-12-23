# Two builds from one tree:
#  - ESP-IDF firmware (IDF_PATH set): idf.py set-target esp32s3 && idf.py build
#  - host build of the safety core + tests (no IDF_PATH): the Makefile is the primary host build; this is its CMake twin.
cmake_minimum_required(VERSION 3.16)

if(DEFINED ENV{IDF_PATH})
    include($ENV{IDF_PATH}/tools/cmake/project.cmake)
    # components/safety_core and components/mock_can are host-built (plain add_library) and stay untouched;
    # IDF sees them through idf_wrap/*. Keep IDF's scan of components/ away from them.
    idf_build_set_property(EXTRA_COMPONENT_EXCLUDE_DIRS
        "${CMAKE_CURRENT_LIST_DIR}/components/safety_core;${CMAKE_CURRENT_LIST_DIR}/components/mock_can" APPEND)
    set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/idf_wrap/safety_core" "${CMAKE_CURRENT_LIST_DIR}/idf_wrap/mock_can")
    idf_build_set_property(MINIMAL_BUILD ON)   # build only main and what it requires (no Wi-Fi, lwip, ... : not used)
    # round-3 I5: esp_app_desc.version = the firmware version string of cn_fw_version.h (it was the IDF default "1" while the fw-info
    # record said "0.2.0"); the ONE place for the version stays the header. OTA itself only uses the fw-info record.
    file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/components/hal_esp32s3/include/cn_fw_version.h" carnav_ver_line REGEX "^#define CN_FW_VERSION_STR ")
    string(REGEX REPLACE "^#define CN_FW_VERSION_STR \"([^\"]*)\".*$" "\\1" PROJECT_VER "${carnav_ver_line}")
    project(carnav_adapter)
    # MED-6: keep ONE NimBLE bond. GCC 14 reports a false -Werror=array-bounds in the bt component (ble_store_nvs.c) when
    # the bond array has one entry. Silence it for the bt component only; no IDF source is patched.
    idf_component_get_property(carnav_bt_lib bt COMPONENT_LIB)
    target_compile_options(${carnav_bt_lib} PRIVATE -Wno-error=array-bounds)
    # OTA release gate (second review M3): record the source tree this ELF was linked from (tools/source_manifest.py);
    # tools/ota_sign.py sign refuses when the tree no longer matches it or the manifest belongs to another ELF.
    # Round-3 L7: the generated sdkconfig of THIS build (${SDKCONFIG}) is hashed too (and the gate's check scripts are in the tree list).
    idf_build_get_property(carnav_python PYTHON)
    add_custom_command(TARGET ${CMAKE_PROJECT_NAME}.elf POST_BUILD
        COMMAND ${carnav_python} ${CMAKE_CURRENT_LIST_DIR}/tools/source_manifest.py --root ${CMAKE_CURRENT_LIST_DIR}
                --elf ${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.elf --sdkconfig ${SDKCONFIG}
                --out ${CMAKE_BINARY_DIR}/source-manifest.txt
        VERBATIM)
else()
    project(carnav_adapter_fw C)
    set(CMAKE_C_STANDARD 11)
    set(CMAKE_C_STANDARD_REQUIRED ON)
    add_compile_options(-Wall -Wextra -Wconversion -Wshadow -Werror)
    enable_testing()

    add_subdirectory(components/safety_core)
    add_subdirectory(components/mock_can)
    add_subdirectory(components/cn_codec)

    file(GLOB TEST_SRC ${CMAKE_SOURCE_DIR}/test/*.c)
    add_executable(cn_tests ${TEST_SRC})
    target_include_directories(cn_tests PRIVATE test components/hal_esp32s3/include components/ble_gatt/include)
    target_link_libraries(cn_tests PRIVATE mock_can safety_core)
    target_compile_definitions(cn_tests PRIVATE CN_TEST_USE_STDIO CN_SRC_DIR="${CMAKE_SOURCE_DIR}/components/safety_core/src")
    add_test(NAME cn_tests COMMAND cn_tests)

    add_executable(cn_codec_tests test/cn_test.c test/codec/test_codec.c)
    target_include_directories(cn_codec_tests PRIVATE test)
    target_link_libraries(cn_codec_tests PRIVATE cn_codec)
    target_compile_definitions(cn_codec_tests PRIVATE CN_TEST_USE_STDIO)
    add_test(NAME cn_codec_tests COMMAND cn_codec_tests)

    add_test(NAME tx_callers COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/check_tx_callers.sh)
    add_test(NAME ble_deps COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/check_ble_deps.sh)
    add_test(NAME pins COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/check_pins.sh)
    add_test(NAME glue_invariants COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/check_glue_invariants.sh)
    add_test(NAME glue_invariants_selftest COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/selftest_glue_invariants.sh)
    add_test(NAME glue_behaviour COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/test_glue.sh)
    add_test(NAME ota COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/test_ota.sh)
endif()
