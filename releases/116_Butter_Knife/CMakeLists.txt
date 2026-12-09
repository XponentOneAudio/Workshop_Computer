set(PICO_BOARD pico CACHE STRING "Board type")

cmake_minimum_required(VERSION 3.13)
include(pico_sdk_import.cmake)
project(butter_knife C CXX ASM)
set(CMAKE_CXX_STANDARD 17)
pico_sdk_init()

add_executable(butter_knife
    main.cpp
    launchpad.cpp
    storage.cpp
)

target_compile_options(butter_knife PRIVATE -Wdouble-promotion -Wfloat-conversion -Wall -Wextra)
target_link_options(butter_knife PRIVATE -Wl,--print-memory-usage)

# ESSENTIAL: prevents crash-on-reset (oscillator startup timing)
target_compile_definitions(butter_knife PRIVATE PICO_XOSC_STARTUP_DELAY_MULTIPLIER=64)

target_include_directories(butter_knife PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(butter_knife
    pico_unique_id pico_stdlib pico_multicore
    hardware_dma hardware_i2c hardware_pwm hardware_adc hardware_spi
    hardware_clocks hardware_uart hardware_flash
    tinyusb_host tinyusb_board
)

# TinyUSB 0.18's host enumeration code (CFG_TUH_MIDI) uses audio-class
# constants that it only includes when device mode is enabled. This card is
# host-only, so include the header for that one file.
set_source_files_properties(${PICO_SDK_PATH}/lib/tinyusb/src/host/usbh.c
    PROPERTIES COMPILE_OPTIONS "-include;class/audio/audio.h")

pico_set_binary_type(butter_knife copy_to_ram)
pico_enable_stdio_usb(butter_knife 0)
pico_enable_stdio_uart(butter_knife 0)
pico_add_extra_outputs(butter_knife)
