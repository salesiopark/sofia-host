cmake_minimum_required(VERSION 3.13)

# Pull in Pico SDK (expects PICO_SDK_PATH environment variable or -DPICO_SDK_PATH=...)
include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(sofia_rp2040 C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

pico_sdk_init()

# Locate sofia-script/2-c relative to sofia-host/hosts/rp2040/firmware
set(SOFIA_2C_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../../sofia-script/2-c" CACHE PATH "Path to sofia-script/2-c")
file(GLOB SOFIA_2C_SRC CONFIGURE_DEPENDS "${SOFIA_2C_DIR}/src/*.c")

add_executable(sofia_rp2040
    main.c
    rp_alloc.c
    rp_crc.c
    rp_flash.c
    rp_proto.c
    rp_host.c
    rp_hal_pico.c
    usb_descriptors.c
    ${SOFIA_2C_SRC}
)

target_include_directories(sofia_rp2040 PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${SOFIA_2C_DIR}/include
)

target_compile_definitions(sofia_rp2040 PRIVATE
    # SofiaScript MCU build profile
    SF_NO_OS=1
    SF_NO_FILE=1
    SF_NO_JSON=0
    SF_STOPCHECK=1
    SF_GC_FIRST=16384
    SF_MAX_DEPTH=128
    SF_MAX_CCALLS=32
    SF_JSON_DEPTH=32
    SF_USER_H="rp_seed.h"
    # RP2040 Core 0 12 KB stack (in main RAM via memmap_rp2040.ld) + Core 1 3.5 KB stack (SCRATCH_X)
    PICO_STACK_SIZE=0x3000
    PICO_CORE1_STACK_SIZE=0x0E00
    PICO_USE_STACK_GUARDS=1
    PICO_FLASH_SIZE_BYTES=2097152
)

pico_set_linker_script(sofia_rp2040 ${CMAKE_CURRENT_LIST_DIR}/memmap_rp2040.ld)

target_compile_options(sofia_rp2040 PRIVATE
    -Wall
    -Wextra
    -Os
)

# Use Pico SDK fast double implementation (Cortex-M0+ No-FPU)
pico_set_double_implementation(sofia_rp2040 pico)

# CRITICAL: disable SDK USB stdio so printf/panic never corrupts COBS framing
pico_enable_stdio_usb(sofia_rp2040 0)
pico_enable_stdio_uart(sofia_rp2040 0)

target_link_libraries(sofia_rp2040 PRIVATE
    pico_stdlib
    pico_multicore
    pico_flash
    pico_rand
    pico_unique_id
    hardware_adc
    hardware_clocks
    hardware_exception
    hardware_flash
    hardware_gpio
    hardware_pwm
    hardware_sync
    hardware_timer
    hardware_watchdog
    tinyusb_device
    tinyusb_board
    m
)

if(PICO_BOARD STREQUAL "pico_w")
    target_link_libraries(sofia_rp2040 PRIVATE pico_cyw43_arch_none)
endif()

pico_add_extra_outputs(sofia_rp2040)
