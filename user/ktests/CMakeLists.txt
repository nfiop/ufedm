cmake_minimum_required(VERSION 3.20)

# This runs as the init process of a VM, see run-ktests.sh
add_executable(ufedm_ktest main.c helpers.c tests.c)

target_include_directories(ufedm_ktest PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/ufedm-dev
)

target_compile_options(ufedm_ktest PRIVATE -Wall -Wextra -Werror)
target_link_options(ufedm_ktest PRIVATE -static)
