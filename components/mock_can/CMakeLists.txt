file(GLOB MC_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
add_library(mock_can STATIC ${MC_SRC})
target_include_directories(mock_can PUBLIC include)
target_link_libraries(mock_can PUBLIC safety_core)
