# ESP-IDF wrapper for components/mock_can (see idf_wrap/safety_core). Compiled in only when CONFIG_CARNAV_MOCK_CAN.
set(MC ${CMAKE_CURRENT_LIST_DIR}/../../components/mock_can)
file(GLOB MC_SRC ${MC}/src/*.c)
idf_component_register(SRCS ${MC_SRC} INCLUDE_DIRS ${MC}/include REQUIRES safety_core)
