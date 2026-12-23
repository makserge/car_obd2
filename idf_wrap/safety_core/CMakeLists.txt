# ESP-IDF wrapper: registers the (read-only, host-built) safety core sources as an IDF component without touching
# components/safety_core. The original components/safety_core directory is excluded from IDF's component scan
# in the top-level CMakeLists.txt.
set(SC ${CMAKE_CURRENT_LIST_DIR}/../../components/safety_core)
file(GLOB SC_SRC ${SC}/src/*.c)
idf_component_register(SRCS ${SC_SRC} INCLUDE_DIRS ${SC}/include)
