file(GLOB SC_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
add_library(safety_core STATIC ${SC_SRC})
target_include_directories(safety_core PUBLIC include)
