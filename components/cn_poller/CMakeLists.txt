# cn_poller: UDS poller / client framework, pure C11, no ESP-IDF headers.
# Depends on safety_core (FSM, gate, ISO-TP, tables) and cn_codec (value store). It does NOT depend on
# any HAL component: frames leave through the safety core's TX gate only.
# The MOCK DID table (mock/cn_poller_mock_table.c) is compiled only when CN_POLLER_WITH_MOCK_TABLE is set
# (mock firmware builds); a real-car build must not contain it.
file(GLOB CN_POLLER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
if(CN_POLLER_WITH_MOCK_TABLE)
    list(APPEND CN_POLLER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/mock/cn_poller_mock_table.c)
endif()
if(COMMAND idf_component_register)
    idf_component_register(SRCS ${CN_POLLER_SRC} INCLUDE_DIRS "include" "mock" REQUIRES safety_core cn_codec)
else()
    add_library(cn_poller STATIC ${CN_POLLER_SRC})
    target_include_directories(cn_poller PUBLIC include mock)
    target_link_libraries(cn_poller PUBLIC safety_core cn_codec)
endif()
