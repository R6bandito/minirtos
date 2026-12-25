cmake_minimum_required(VERSION 3.16)
project(minirtos LANGUAGES C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Automatically select cortex_m4 port when cross-compiling, otherwise host_test
if(CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_PROCESSOR STREQUAL "cortex-m4")
    set(MR_DEFAULT_PORT "cortex_m4")
else()
    set(MR_DEFAULT_PORT "host_test")
endif()

set(MR_PORT "${MR_DEFAULT_PORT}" CACHE STRING "Target port layer (host_test or cortex_m4)")
set_property(CACHE MR_PORT PROPERTY STRINGS "host_test" "cortex_m4")

set(MR_WARN_FLAGS -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wstrict-prototypes)

set(MR_CORE_SOURCES
    src/mr_kernel.c
)

if(MR_PORT STREQUAL "cortex_m4")
    enable_language(ASM)
    # Cortex-M4 port sources (.c / .S) will be added in Step 3
    set(MR_PORT_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/port")
elseif(MR_PORT STREQUAL "host_test")
    # Host simulation port sources will be added in Step 2
    set(MR_PORT_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/port")
else()
    message(FATAL_ERROR "Unsupported MR_PORT='${MR_PORT}'")
endif()

add_library(minirtos STATIC ${MR_CORE_SOURCES})
target_include_directories(minirtos
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${MR_PORT_INCLUDE_DIR}"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_options(minirtos PRIVATE ${MR_WARN_FLAGS})

# Host unit tests (enabled only when building for host_test)
if(MR_PORT STREQUAL "host_test")
    enable_testing()

    add_executable(test_s1_layout_list tests/host/test_s1_layout_list.c)
    target_link_libraries(test_s1_layout_list PRIVATE minirtos)
    target_include_directories(test_s1_layout_list PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_options(test_s1_layout_list PRIVATE ${MR_WARN_FLAGS})

    add_test(NAME test_s1_layout_list COMMAND test_s1_layout_list)
endif()
