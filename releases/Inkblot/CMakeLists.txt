set(PICO_BOARD pico CACHE STRING "Board type")

cmake_minimum_required(VERSION 3.13)
include(pico_sdk_import.cmake)
project(inkblot C CXX ASM)
set(CMAKE_CXX_STANDARD 17)
pico_sdk_init()

add_executable(inkblot
    main.cpp
    launchpad.cpp
    scenes.cpp
    engine.cpp
    pool.cpp
    recorder.cpp
    storage.cpp
)

target_compile_options(inkblot PRIVATE -Wdouble-promotion -Wfloat-conversion -Wall -Wextra -O2)
target_link_options(inkblot PRIVATE -Wl,--print-memory-usage)

# ESSENTIAL: prevents crash-on-reset (oscillator startup timing)
target_compile_definitions(inkblot PRIVATE PICO_XOSC_STARTUP_DELAY_MULTIPLIER=64)

target_include_directories(inkblot PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(inkblot
    pico_unique_id pico_stdlib pico_multicore
    hardware_dma hardware_i2c hardware_pwm hardware_adc hardware_spi
    hardware_clocks hardware_flash
    tinyusb_host tinyusb_board
)

# TinyUSB 0.18 (Pico SDK 2.2.0): the host enumeration code (CFG_TUH_MIDI)
# uses audio-class constants that it only includes when device mode is
# enabled. This card is host-only, so include the header for that one file.
# (Same workaround as 116_Butter_Knife.)
set_source_files_properties(${PICO_SDK_PATH}/lib/tinyusb/src/host/usbh.c
    PROPERTIES COMPILE_OPTIONS "-include;class/audio/audio.h")

# Code runs from RAM, so core 0 keeps running while core 1 writes flash.
pico_set_binary_type(inkblot copy_to_ram)
pico_enable_stdio_usb(inkblot 0)
pico_enable_stdio_uart(inkblot 0)
pico_add_extra_outputs(inkblot)

# ComputerCard's LED setup trips a GCC -Warray-bounds false positive once
# the constructor is inlined (PWM slice numbers are always 0-7 on RP2040).
set_source_files_properties(main.cpp PROPERTIES COMPILE_OPTIONS "-Wno-array-bounds")
