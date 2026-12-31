/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#include "fx_backend.h"

#include "../../storage/fx3_qspi_layout.h"
#include "snes_bus.h"

#include "hardware/regs/addressmap.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico.h"

#ifndef PICO_FLASH_SIZE_BYTES
#error "PICO_FLASH_SIZE_BYTES must describe the SDK flash access limit"
#endif

extern "C" const uint8_t __flash_binary_end;

#if SUPERFX3_AOT
static std::atomic<uint32_t> g_rom_generation {0};
void fx3_aot_rom_changed() { g_rom_generation.fetch_add(1, std::memory_order_acq_rel); }
static uint32_t fx_rom_generation(void*) { return g_rom_generation.load(std::memory_order_acquire); }
#endif

bool fx3_qspi_rom_init(Rp2350FxBackendContext& context, uint32_t nor_size) {
    // JEDEC density is log2(bytes); SFDP-compatible SPI NOR devices use this encoding.
    uint8_t command[4] = {0x9F, 0, 0, 0};
    uint8_t response[4]{};
    // Startup has not launched core 1; mask local interrupts while XIP is suspended.
    const uint32_t irq_state = save_and_disable_interrupts();
    flash_do_cmd(command, response, sizeof(command));
    restore_interrupts(irq_state);
    if (!response[1] || response[1] == 0xFF || response[3] < 19u || response[3] > 25u)
        return false;
    const uint32_t physical_size = 1u << response[3];
    if (!fx3_qspi::configure(physical_size, nor_size, PICO_FLASH_SIZE_BYTES))
        return false;
    const uintptr_t rom_start = static_cast<uintptr_t>(XIP_BASE) + fx3_qspi::layout().rom_offset;
    const uintptr_t save_start = static_cast<uintptr_t>(XIP_BASE) + fx3_qspi::layout().save_offset;
    const uintptr_t firmware_end = reinterpret_cast<uintptr_t>(&__flash_binary_end);

    // Firmware, the save journal, and FX-visible ROM share the primary QSPI device.
    // The external SNES game/program ROM is not mapped into this device.
    // Refuse to boot if the linked firmware has grown into persistent save data.
    if (firmware_end > save_start)
        return false;

    context.rom = reinterpret_cast<const uint8_t*>(rom_start);
    context.rom_size = fx3_qspi::layout().rom_size;
    context.rom_mirror_size = context.rom_size == nor_size ? nor_size : 0u;
    return true;
}

// Reads one byte from the linear GSU-visible ROM reserved in primary QSPI flash.
uint8_t __not_in_flash_func(fx3_qspi_rom_read)(void* context, uint32_t offset) {
    auto* ctx = static_cast<Rp2350FxBackendContext*>(context);
    if (!ctx || !ctx->rom)
        return 0xFF;
    // Mirror a complete small NOR image; never mistake a truncated prefix for a complete image.
    if (ctx->rom_mirror_size)
        offset &= ctx->rom_mirror_size - 1u;
    return offset < ctx->rom_size ? ctx->rom[offset] : 0xFF;
}

// Forwards a linear core ROM offset to the configured FX-ROM backend.
static uint8_t __not_in_flash_func(fx_rom_read)(void* context, uint32_t offset) {
    auto* ctx = static_cast<Rp2350FxBackendContext*>(context);
    if (!ctx || !ctx->rom_read)
        return 0xFF;

    return ctx->rom_read(ctx, offset);
}

// Reads one shared RAM byte through a lock-free atomic load.
static uint8_t __not_in_flash_func(fx_ram_read)(void* context, uint32_t address) {
    auto* ctx = static_cast<Rp2350FxBackendContext*>(context);
    if (!ctx || !ctx->ram || address >= ctx->ram_size)
        return 0xFF;

    return ctx->ram[address].load(std::memory_order_relaxed);
}

// Writes one shared RAM byte through a lock-free atomic store.
static void __not_in_flash_func(fx_ram_write)(void* context, uint32_t address, uint8_t value) {
    auto* ctx = static_cast<Rp2350FxBackendContext*>(context);
    if (!ctx || !ctx->ram || address >= ctx->ram_size)
        return;

    ctx->ram[address].store(value, std::memory_order_relaxed);
}

// Forwards the core IRQ state to the cartridge-edge IRQ driver.
static void __not_in_flash_func(fx_set_irq)(void* context, bool asserted) {
    auto* ctx = static_cast<Rp2350FxBackendContext*>(context);

    if (ctx && ctx->irq_write) ctx->irq_write(ctx, asserted);
}

FxBackend fx_backend_create(Rp2350FxBackendContext* context) {
    FxBackend backend{};

    backend.context = context;
    backend.rom_read = fx_rom_read;
#if SUPERFX3_AOT
    backend.rom_generation = fx_rom_generation;
#endif
    // cpu_rom_read remains null because SNES CPU ROM reads stay on the parallel-ROM/PIO path.
    backend.ram_read = fx_ram_read;
    backend.ram_write = fx_ram_write;
    backend.set_irq = fx_set_irq;

    return backend;
}

bool fx_backend_sd_safe(const FxBackend& backend) {
    const uintptr_t context = reinterpret_cast<uintptr_t>(backend.context);
    if (context < SRAM_BASE || context > SRAM_END - sizeof(Rp2350FxBackendContext))
        return false;
    const auto* ctx = static_cast<const Rp2350FxBackendContext*>(backend.context);
    const uintptr_t ram = reinterpret_cast<uintptr_t>(ctx->ram);
    return ram >= SRAM_BASE && ram < SRAM_END && ctx->ram_size <= SRAM_END - ram &&
        backend.ram_read == fx_ram_read && backend.ram_write == fx_ram_write &&
        backend.set_irq == fx_set_irq && ctx->irq_write == snes_irq_write;
}
