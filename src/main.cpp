/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 *
 * Portions of this software are based on MesenCE's GSU implementation (GPLv3).
 *
 * Special thanks to Randy Linden, Sunlit, and kandowantu.
 * Dedicated to Rebecca Heineman and Jennell Jaquays.
 */

#include <atomic>

#include "audio/fx3_audio_stream.h"
#include "video/fx3_video_stream.h"
#include "platform/rp2350/snes_bus.h"
#include "fx/fx_core.h"
#include "platform/rp2350/fx3_audio_sd.h"
#include "platform/rp2350/fx3_video_sd.h"
#include "platform/rp2350/fx_backend.h"
#include "platform/rp2350/fx_sync.h"
#include "platform/rp2350/parallel_rom_gpio.h"
#include "platform/rp2350/snes_pio.h"
#include "platform/rp2350/qspi_save.h"
#include "platform/rp2350/qspi_bus.h"
#include "storage/fx3_qspi_layout.h"
#include "usb/usb_rom_loader.h"

#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "pico/multicore.h"
#include "pico/flash.h"
#include "pico.h"
#include "pico/stdlib.h"
#include "pico/time.h"

static constexpr uint32_t FX3_SYS_CLOCK_HZ = 150000000u;                ///< Required RP2350B system clock for FX3.
static constexpr uint32_t RAM_SIZE = 128u * 1024u;                      ///< Shared SRAM backing SuperFX banks $70-$71.

static_assert(std::atomic<uint8_t>::is_always_lock_free,
              "Shared SuperFX RAM requires lock-free byte atomics on RP2350.");
static_assert(sizeof(std::atomic<uint8_t>) == sizeof(uint8_t),
              "Shared SuperFX RAM assumes one byte of storage per atomic byte.");

#if SUPERFX3_AOT
extern "C" const FxAotModule fx3_aot_module;
#endif

static SuperFx fx;
alignas(4) static std::atomic<uint8_t> g_ram[RAM_SIZE];
/// Core-1 startup acknowledgement before enabling bus traffic.
enum class Core1Startup : uint8_t { Starting, Ready, Failed };
static std::atomic<Core1Startup> g_core1_startup {Core1Startup::Starting};
static std::atomic<bool> g_run_cores {false};

// Fatal faults retain USB diagnostics with the console bus isolated.
[[noreturn]] static void firmware_failure(const char* stage, const char* reason, bool runtime = false) {
    g_run_cores.store(false, std::memory_order_release);
    if (runtime) {
        qspi_save_set_enabled(false);
        usb_rom_loader_set_runtime_fault(stage, reason);
    } else
        usb_rom_loader_set_startup_fault(stage, reason);
    (void)usb_rom_loader_init();
    while (true) {
        usb_rom_loader_set_enabled(snes_bus_fault_usb_mode());
        usb_rom_loader_task();
        tight_loop_contents();
    }
}

static Rp2350FxBackendContext g_fx_backend_context {
    nullptr, 0, RAM_SIZE,
    g_ram,
    fx3_qspi_rom_read, snes_irq_write
};

// Runs the SuperFX execution service continuously on RP2350 core 1.
void __not_in_flash_func(core1_main)() {
    if (!flash_safe_execute_core_init()) {
        g_core1_startup.store(Core1Startup::Failed, std::memory_order_release);
        while (true)
            tight_loop_contents();
    }
    g_core1_startup.store(Core1Startup::Ready, std::memory_order_release);
    // Core 0 releases this gate only after startup completes successfully.
    while (!g_run_cores.load(std::memory_order_acquire))
        tight_loop_contents();
    uint8_t audio_service = 0;
    while (true) {
        if (!audio_service++
#if SUPERFX3_AOT
            || (fx.aot_enabled() && audio_service > 16)
#endif
        ) {
            while (!g_run_cores.load(std::memory_order_acquire))
                tight_loop_contents();
#if SUPERFX3_AOT
            // Native slices batch up to 16 instructions; keep A/V service frequent.
            audio_service = 1;
#endif
            fx3_audio_task();
            fx_sync_core1_service();
            fx3_video_task();
        }
        if (!fx_sync_core1_service())
            tight_loop_contents();
    }
}

// Initializes shared RAM, the SuperFX core, PIO bus service, and the second core.
int main() {
    snes_bus_init();
    if (clock_get_hz(clk_sys) != FX3_SYS_CLOCK_HZ)
        firmware_failure("Clock", "FX3 requires clk_sys = 150 MHz");
    for (auto& byte : g_ram)
        std::atomic_init(&byte, static_cast<uint8_t>(0));

    const uint32_t nor_size = parallel_rom_gpio_boot_capacity();
    const ParallelRomBus parallel = parallel_rom_gpio_bus();
    const SnesRomInfo installed = snes_rom_installed_info({parallel.context, parallel.read});
    snes_pio_bind_ram(g_ram, RAM_SIZE);
    snes_pio_set_rom_map(installed.map, installed.ram_size);

    // FX3 reads the game's FX-visible ROM mapping from the primary QSPI flash
    // through XIP. Parallel NOR holds the canonical game's SNES-visible mapping.
    if (!fx3_qspi_rom_init(g_fx_backend_context,
                           nor_size ? nor_size : ParallelRomProgrammer::MAX_CAPACITY))
        firmware_failure("QSPI layout", "Unsupported QSPI geometry or firmware overlaps saves");
    // An unverified NOR must not cause writes into a guessed save partition.
    qspi_save_init(g_ram, nor_size && snes_rom_has_persistent_ram(installed));
    // The optional SD card is opened lazily by asset requests, never at boot.
    fx3_audio_init(fx3_audio_sd_source());

    FxBackend backend = fx_backend_create(&g_fx_backend_context);
    backend.save = qspi_save_now;

    #if SUPERFX3_CHIP == 1
    fx.init(fx1_config, backend);
#elif SUPERFX3_CHIP == 2
    fx.init(fx2_config, backend);
#else
    fx.init(fx3_config, backend);
#endif
#if SUPERFX3_AOT
    if (installed.map == SnesRomMap::Fx3 || installed.map == SnesRomMap::Fx3Physical)
        (void)fx.configure_aot(&fx3_aot_module);
#endif
    fx_sync_init(fx, backend);
    fx3_video_init(fx3_video_sd_source(), g_ram, fx_sync_video_acquire, fx_sync_video_release);
    // Initialize USB disconnected, and start neither the cartridge bus nor
    // normal programming until both cores participate in SDK flash lockout.
    if (!usb_rom_loader_init())
        firmware_failure("USB", "Unable to initialize TinyUSB");
    if (!flash_safe_execute_core_init())
        firmware_failure("Core 0", "Unable to initialize flash safety");
    multicore_launch_core1(core1_main);
    const uint64_t core1_deadline = time_us_64() + 250000u;
    while (true) {
        const Core1Startup state = g_core1_startup.load(std::memory_order_acquire);
        if (state == Core1Startup::Ready)
            break;
        if (state == Core1Startup::Failed)
            firmware_failure("Core 1", "Unable to initialize flash safety");
        if (time_us_64() >= core1_deadline)
            firmware_failure("Core 1", "Startup acknowledgement timed out");
        tight_loop_contents();
    }

    if (!nor_size)
        snes_bus_set_console_allowed(false);
    if (const char* error = snes_bus_start(fx))
        firmware_failure("SNES bus", error);
    g_run_cores.store(true, std::memory_order_release);
    usb_rom_loader_set_enabled(snes_bus_usb_mode());

    while (true) { // core0 loop
        if (snes_bus_console_mode())
            snes_pio_priority_poll();
        snes_bus_poll_presence();
        if (!snes_bus_usb_mode())
            usb_rom_loader_set_enabled(false);
        snes_bus_service();
        if (const char* error = snes_bus_fault_reason())
            firmware_failure("SNES bus", error, true);
        qspi_bus_core0_service();
        qspi_save_task();
        usb_rom_loader_set_enabled(snes_bus_usb_mode());
        usb_rom_loader_task();
        tight_loop_contents();
    }
}
