/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <atomic>
#include <stdint.h>

#include "../../fx/fx_core.h"

/// Shared RP2350 memory and IRQ bindings for the portable core.
struct Rp2350FxBackendContext {
    const uint8_t* rom;                                                 ///< Linear FX ROM image stored in the RP2350 QSPI/XIP address space.
    uint32_t rom_size;                                                  ///< Size of the linear FX ROM image in bytes.
    uint32_t ram_size;                                                  ///< Size of CPU-visible FX SRAM in bytes.

    std::atomic<uint8_t>* ram;                                          ///< Shared FX SRAM accessed by both RP2350 cores.

    uint8_t (*rom_read)(void* context, uint32_t offset);                ///< Reads one byte from a linear FX ROM offset.
    void (*irq_write)(void* context, bool asserted);                    ///< Callback used to assert or release the SNES IRQ line.
    uint32_t rom_mirror_size = 0;                                       ///< Full-device alias period in bytes, zero for a partial copy.
};

/// Detects QSPI density and bounds the ROM and save regions before startup.
bool fx3_qspi_rom_init(Rp2350FxBackendContext& context, uint32_t nor_size);

/// Returns open-bus data outside the fitted linear ROM partition.
uint8_t fx3_qspi_rom_read(void* context, uint32_t offset);

/// Builds the callback table used by the portable SuperFX core.
FxBackend fx_backend_create(Rp2350FxBackendContext* context);

/// Validates the production SRAM callbacks/context used during a live SD window.
bool fx_backend_sd_safe(const FxBackend& backend);

#if SUPERFX3_AOT
/// Invalidates verified native code before any game ROM programming begins.
void fx3_aot_rom_changed();
#endif
