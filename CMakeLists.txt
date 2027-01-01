cmake_minimum_required(VERSION 3.13...3.31)

# The firmware is physically tied to boards/snes_fx3.h. Pico SDK 2.x must know
# both the custom board search path and selected board before SDK import.
list(APPEND PICO_BOARD_HEADER_DIRS "${CMAKE_CURRENT_LIST_DIR}/boards")
set(PICO_BOARD snes_fx3 CACHE STRING "Pico board")

if(NOT PICO_BOARD STREQUAL "snes_fx3")
    message(FATAL_ERROR "SuperFX3 firmware requires PICO_BOARD=snes_fx3; found ${PICO_BOARD}.")
endif()

if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/pico_sdk_import.cmake")
    include("${CMAKE_CURRENT_LIST_DIR}/pico_sdk_import.cmake")
elseif(DEFINED ENV{PICO_SDK_PATH} AND EXISTS "$ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake")
    include("$ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake")
else()
    message(FATAL_ERROR "Set PICO_SDK_PATH or copy pico_sdk_import.cmake into the project root.")
endif()

project(superfx3 VERSION 1.0.0 LANGUAGES C CXX ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

pico_sdk_init()

if(PICO_SDK_VERSION_STRING VERSION_LESS "2.3.0")
    message(FATAL_ERROR "SuperFX3 requires Pico SDK 2.3.0 or newer; found ${PICO_SDK_VERSION_STRING}.")
endif()

add_executable(superfx3
    src/main.cpp

    src/audio/fx3_audio_stream.cpp
    src/video/fx3_video_stream.cpp

    src/fx/fx_core.cpp
    src/fx/fx_aot.cpp
    src/fx/fx_decode.cpp
    src/fx/fx_ops_control.cpp
    src/fx/fx_ops_alu.cpp
    src/fx/fx_ops_data.cpp
    src/fx/fx_memory.cpp
    src/fx/fx_registers.cpp
    src/fx/fx_graphics.cpp
    src/fx/fx3_graphics.cpp
    src/fx/fx3_commands.cpp

    src/storage/fx3_save_journal.cpp
    src/storage/parallel_rom_programmer.cpp
    src/storage/snes_rom_layout.cpp
    src/storage/snes_rom_installer.cpp
    src/storage/usb_rom_volume.cpp

    src/platform/rp2350/fx_backend.cpp
    src/platform/rp2350/fx3_audio_sd.cpp
    src/platform/rp2350/fx3_video_sd.cpp
    src/platform/rp2350/sd_audio_source.cpp
    src/platform/rp2350/fx_sync.cpp
    src/platform/rp2350/snes_bus.cpp
    src/platform/rp2350/snes_pio.cpp
    src/platform/rp2350/parallel_rom_gpio.cpp
    src/platform/rp2350/qspi_save.cpp
    src/platform/rp2350/qspi_bus.cpp
    src/platform/rp2350/qspi_sd.cpp
    src/platform/rp2350/qspi_rom.cpp

    src/usb/usb_descriptors.cpp
    src/usb/usb_rom_loader.cpp
)

# Pioasm generates snes_bus.pio.h and adds its generated include directory to this target.
pico_generate_pio_header(
    superfx3
    ${CMAKE_CURRENT_LIST_DIR}/src/platform/rp2350/snes_bus.pio
)

target_include_directories(superfx3 PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/src
    ${CMAKE_CURRENT_LIST_DIR}/src/fx
    ${CMAKE_CURRENT_LIST_DIR}/src/platform/rp2350
    ${CMAKE_CURRENT_LIST_DIR}/src/usb
)

option(SUPERFX3_ROM_WRITE_PROTECTED "Disable NOR and QSPI game ROM writes" OFF)
option(SUPERFX3_NOR_ONLY "Enable autonomous NOR-only console bring-up" OFF)
option(SUPERFX3_PAL "Use PAL master clock for legacy GSU pacing" OFF)
set(SUPERFX3_MIN_QSPI_SIZE_BYTES 524288 CACHE STRING "Minimum fitted QSPI capacity for firmware size check (bytes)")
set(SUPERFX3_CHIP 3 CACHE STRING "Execution profile: 1=GSU1, 2=GSU2, 3=FX3")
if(NOT SUPERFX3_CHIP MATCHES "^[123]$")
    message(FATAL_ERROR "SUPERFX3_CHIP must be 1, 2 or 3")
endif()

target_compile_definitions(superfx3 PRIVATE
    SUPERFX3_CHIP=${SUPERFX3_CHIP}
    SUPERFX3_PAL=$<BOOL:${SUPERFX3_PAL}>
    SUPERFX3_NOR_ONLY=$<BOOL:${SUPERFX3_NOR_ONLY}>
    SUPERFX3_ROM_WRITE_PROTECTED=$<BOOL:${SUPERFX3_ROM_WRITE_PROTECTED}>
    PARAM_ASSERTIONS_ENABLED_HARDWARE_PIO=0
    PICO_NO_RAM_VECTOR_TABLE=0
)
# Live SD roots must not acquire compiler-generated flash jump/lookup tables.
set_source_files_properties(
    src/audio/fx3_audio_stream.cpp
    src/video/fx3_video_stream.cpp
    src/fx/fx_registers.cpp
    src/platform/rp2350/fx_sync.cpp
    src/platform/rp2350/fx_backend.cpp
    src/platform/rp2350/snes_pio.cpp
    src/platform/rp2350/snes_bus.cpp
    src/platform/rp2350/qspi_bus.cpp
    src/platform/rp2350/qspi_sd.cpp
    PROPERTIES COMPILE_OPTIONS "-O2;-fno-jump-tables;-fno-tree-switch-conversion;-fno-lto"
)

target_compile_options(superfx3 PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wpedantic>
)

target_link_libraries(superfx3 PRIVATE
    hardware_clocks
    hardware_dma
    hardware_gpio
    hardware_flash
    hardware_irq
    hardware_pio
    pico_multicore
    pico_flash
    pico_sync
    pico_unique_id
    pico_stdlib
    tinyusb_device
    tinyusb_board
)

pico_enable_stdio_uart(superfx3 0)
pico_enable_stdio_usb(superfx3 0)
pico_add_extra_outputs(superfx3)
# The diagnostic ROM is intentionally a separate target. Firmware-only builds do
# not need cc65, while `fx3_testrom` gives us the 65816 supervisor and GSU-visible ROM.
find_package(Python3 3.10 COMPONENTS Interpreter REQUIRED)

set(SUPERFX3_AOT_ROM "" CACHE FILEPATH "Canonical FX3 ROM bound to native code (empty for interpreter only)")
set(SUPERFX3_AOT_ENTRIES "" CACHE STRING "GSU entry addresses or linker symbols, separated by semicolons")
set(SUPERFX3_AOT_BINARY "" CACHE FILEPATH "Optional assembled GSU binary for source-aware translation")
set(SUPERFX3_AOT_BASE "01:0000" CACHE STRING "GSU binary load bank:address")
set(SUPERFX3_AOT_SYMBOLS "" CACHE FILEPATH "Optional ld65 labels for the GSU binary")
if(SUPERFX3_AOT_ROM)
    if(NOT SUPERFX3_AOT_ENTRIES)
        message(FATAL_ERROR "AOT requires SUPERFX3_AOT_ENTRIES")
    endif()
    get_filename_component(AOT_ROM "${SUPERFX3_AOT_ROM}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    set(AOT_DEPENDS "${AOT_ROM}" src/tools/gsu_aot.py src/tools/make_snes_rom_image.py src/fx/fx_aot.h)
    if(SUPERFX3_AOT_BINARY)
        get_filename_component(AOT_BINARY "${SUPERFX3_AOT_BINARY}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
        set(AOT_ARGS binary "${AOT_BINARY}" "${CMAKE_CURRENT_BINARY_DIR}/fx3_aot.c"
                     --base "${SUPERFX3_AOT_BASE}" --identity-rom "${AOT_ROM}")
        list(APPEND AOT_DEPENDS "${AOT_BINARY}")
        if(SUPERFX3_AOT_SYMBOLS)
            get_filename_component(AOT_SYMBOLS "${SUPERFX3_AOT_SYMBOLS}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
            list(APPEND AOT_ARGS --symbols "${AOT_SYMBOLS}")
            list(APPEND AOT_DEPENDS "${AOT_SYMBOLS}")
        endif()
    else()
        if(SUPERFX3_AOT_SYMBOLS)
            message(FATAL_ERROR "AOT symbols require SUPERFX3_AOT_BINARY")
        endif()
        set(AOT_ARGS rom "${AOT_ROM}" "${CMAKE_CURRENT_BINARY_DIR}/fx3_aot.c")
    endif()
    foreach(ENTRY IN LISTS SUPERFX3_AOT_ENTRIES)
        list(APPEND AOT_ARGS --entry "${ENTRY}")
    endforeach()
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/fx3_aot_inputs.txt" CONTENT "${AOT_ARGS}\n")
    list(APPEND AOT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/fx3_aot_inputs.txt")
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/fx3_aot.c" "${CMAKE_CURRENT_BINARY_DIR}/fx3_aot.json"
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_LIST_DIR}/src/tools/gsu_aot.py" ${AOT_ARGS}
        DEPENDS ${AOT_DEPENDS}
        COMMENT "Translating matching FX3 GSU code to C"
        VERBATIM
    )
    target_sources(superfx3 PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/fx3_aot.c")
    target_compile_definitions(superfx3 PRIVATE SUPERFX3_AOT=1)
elseif(SUPERFX3_AOT_BINARY OR SUPERFX3_AOT_SYMBOLS OR SUPERFX3_AOT_ENTRIES)
    message(FATAL_ERROR "AOT inputs require SUPERFX3_AOT_ROM for runtime identity validation")
endif()

# NOR-only mode disables live SD servicing; its IRQ roots can be removed by the linker.
if(NOT SUPERFX3_NOR_ONLY)
    add_custom_command(TARGET superfx3 POST_BUILD
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_LIST_DIR}/src/tools/check_qspi_sd_sram.py
                $<TARGET_FILE:superfx3> --objdump ${CMAKE_OBJDUMP}
        VERBATIM
    )
endif()

add_custom_command(
    TARGET superfx3
    POST_BUILD
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_LIST_DIR}/src/tools/check_firmware_size.py
            ${CMAKE_CURRENT_BINARY_DIR}/superfx3.bin
            $<TARGET_FILE:superfx3>
            --flash-size "${SUPERFX3_MIN_QSPI_SIZE_BYTES}"
    COMMENT "Checking SuperFX3 firmware size"
    VERBATIM
)
set(SUPERFX3_DIAG_NOR_MBIT 128 CACHE STRING "Diagnostic parallel NOR capacity (Mbit)")
set(SUPERFX3_DIAG_QSPI_MBIT 32 CACHE STRING "Diagnostic QSPI capacity (Mbit)")
add_custom_target(fx3_testrom
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/testrom/build.py
            --build-dir ${CMAKE_BINARY_DIR}/testrom
            --chip-size-mbit ${SUPERFX3_DIAG_NOR_MBIT}
            --qspi-size-mbit ${SUPERFX3_DIAG_QSPI_MBIT}
    WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
    COMMENT "Building FX3 diagnostic ROM"
    VERBATIM
)

add_custom_target(fx3_testrom_check
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/testrom/build.py
            --check --build-dir ${CMAKE_BINARY_DIR}/testrom-check
    WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
    COMMENT "Checking FX3 diagnostic ROM sources"
    VERBATIM
)
