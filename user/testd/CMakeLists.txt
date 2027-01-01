cmake_minimum_required(VERSION 3.20)

add_executable(testd main.c aux_channel.c ecc-sw-hamming.c)

# FIXME: Consider using the exposed setting from the ufedm-dev.cmake file itself
target_include_directories(testd PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/ufedm-dev
)

target_link_libraries(testd PRIVATE
    ${UFEDM_DEV_LIBRARY}
)

add_dependencies(testd ufedm-dev)

target_compile_options(testd PRIVATE -Wall -Wextra -Werror)
target_link_options(testd PRIVATE -static)

# Optional: debug build support
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(testd PRIVATE -O0 -g)
endif()

