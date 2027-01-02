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
    src/mr_sched.c
    src/mr_tick.c
    src/mr_waitq.c
    src/mr_sem.c
    src/mr_mq.c
)

if(MR_PORT STREQUAL "cortex_m4")
    enable_language(ASM)
    # Step 3: Cortex-M4 BASEPRI / SCB / stack-init C foundation + SVC/PendSV asm.
    list(APPEND MR_CORE_SOURCES
        port/cortex_m4/mr_port_cm4.c
        port/cortex_m4/mr_port_asm.S
    )
    set(MR_PORT_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/port")
elseif(MR_PORT STREQUAL "host_test")
    list(APPEND MR_CORE_SOURCES
        port/host_test/mr_port_host.c
    )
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

    add_executable(test_s2a_core_locks tests/host/test_s2a_core_locks.c)
    target_link_libraries(test_s2a_core_locks PRIVATE minirtos)
    target_include_directories(test_s2a_core_locks
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/port/host_test"
    )
    target_compile_options(test_s2a_core_locks PRIVATE ${MR_WARN_FLAGS})
    add_test(NAME test_s2a_core_locks COMMAND test_s2a_core_locks)

    add_executable(test_s2b_sched_idle tests/host/test_s2b_sched_idle.c)
    target_link_libraries(test_s2b_sched_idle PRIVATE minirtos)
    target_include_directories(test_s2b_sched_idle
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/port/host_test"
    )
    target_compile_options(test_s2b_sched_idle PRIVATE ${MR_WARN_FLAGS})
    add_test(NAME test_s2b_sched_idle COMMAND test_s2b_sched_idle)

    add_executable(test_s2c_task_init_del tests/host/test_s2c_task_init_del.c)
    target_link_libraries(test_s2c_task_init_del PRIVATE minirtos)
    target_include_directories(test_s2c_task_init_del
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/port/host_test"
    )
    target_compile_options(test_s2c_task_init_del PRIVATE ${MR_WARN_FLAGS})
    add_test(NAME test_s2c_task_init_del COMMAND test_s2c_task_init_del)

    add_executable(test_s2c_task_exit tests/host/test_s2c_task_exit.c)
    target_link_libraries(test_s2c_task_exit PRIVATE minirtos)
    target_include_directories(test_s2c_task_exit
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/port/host_test"
    )
    target_compile_options(test_s2c_task_exit PRIVATE ${MR_WARN_FLAGS})
    add_test(NAME test_s2c_task_exit COMMAND test_s2c_task_exit)

    # Dedicated Level-2 invariant audit build (keeps default `minirtos` at Level 1)
    add_library(minirtos_audit STATIC ${MR_CORE_SOURCES})
    target_include_directories(minirtos_audit
        PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${MR_PORT_INCLUDE_DIR}"
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_compile_definitions(minirtos_audit PUBLIC MR_CFG_CHECK_LEVEL=2)
    target_compile_options(minirtos_audit PRIVATE ${MR_WARN_FLAGS})

    add_executable(test_s2c_lifecycle_full tests/host/test_s2c_lifecycle_full.c)
    target_link_libraries(test_s2c_lifecycle_full PRIVATE minirtos_audit)
    target_include_directories(test_s2c_lifecycle_full
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/port/host_test"
    )
    target_compile_options(test_s2c_lifecycle_full PRIVATE ${MR_WARN_FLAGS})
    add_test(NAME test_s2c_lifecycle_full COMMAND test_s2c_lifecycle_full)

    add_executable(test_s4_tick_delay tests/host/test_s4_tick_delay.c)
    target_link_libraries(test_s4_tick_delay PRIVATE minirtos_audit)
    target_include_directories(test_s4_tick_delay
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/port/host_test"
    )
    target_compile_options(test_s4_tick_delay PRIVATE ${MR_WARN_FLAGS})
    add_test(NAME test_s4_tick_delay COMMAND test_s4_tick_delay)

    add_executable(test_s5a_waitq tests/host/test_s5a_waitq.c)
    target_link_libraries(test_s5a_waitq PRIVATE minirtos_audit)
    target_include_directories(test_s5a_waitq
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/port/host_test"
    )
    target_compile_options(test_s5a_waitq PRIVATE ${MR_WARN_FLAGS})
    add_test(NAME test_s5a_waitq COMMAND test_s5a_waitq)

    add_executable(test_s5b_sem tests/host/test_s5b_sem.c)
    target_link_libraries(test_s5b_sem PRIVATE minirtos_audit)
    target_include_directories(test_s5b_sem
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/port/host_test"
    )
    target_compile_options(test_s5b_sem PRIVATE ${MR_WARN_FLAGS})
    add_test(NAME test_s5b_sem COMMAND test_s5b_sem)

    add_executable(test_s5c_mq tests/host/test_s5c_mq.c)
    target_link_libraries(test_s5c_mq PRIVATE minirtos_audit)
    target_include_directories(test_s5c_mq
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/port/host_test"
    )
    target_compile_options(test_s5c_mq PRIVATE ${MR_WARN_FLAGS})
    add_test(NAME test_s5c_mq COMMAND test_s5c_mq)
endif()
