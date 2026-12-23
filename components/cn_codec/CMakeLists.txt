# cn_codec: pure C11 wire codec. Built by ESP-IDF (idf_component_register) or by the host CMake build.
# INV-11: no REQUIRES on any CAN-side component. Only the standard C library is used.
file(GLOB CN_CODEC_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
if(COMMAND idf_component_register)
    idf_component_register(SRCS ${CN_CODEC_SRC} INCLUDE_DIRS "include")
else()
    add_library(cn_codec STATIC ${CN_CODEC_SRC})
    target_include_directories(cn_codec PUBLIC include)
endif()
