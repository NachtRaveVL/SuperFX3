/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#include "qspi_rom.h"
#include "fx_backend.h"

#include "snes_bus.h"
#include "qspi_bus.h"
#include "storage/fx3_qspi_layout.h"
#include "storage/rom_write_policy.h"
#include "hardware/flash.h"
#include "hardware/regs/addressmap.h"
#include "pico/flash.h"

#include <cstring>

#if PICO_FLASH_ASSUME_CORE0_SAFE || PICO_FLASH_ASSUME_CORE1_SAFE
#error "QSPI installation requires SDK lockout on both cores"
#endif

namespace {
/// One synchronous QSPI sector transaction and its verification result.
struct RomSector {
    uint32_t offset;
    const uint8_t* data;
    bool ok;
};

void program_sector(void* context) {
    auto& sector = *static_cast<RomSector*>(context);
    // The other core is parked and local interrupts are disabled. Only SDK
    // SRAM/ROM routines run without XIP; it is restored before verification.
    flash_range_erase(sector.offset, FLASH_SECTOR_SIZE);
    flash_range_program(sector.offset, sector.data, FLASH_SECTOR_SIZE);
    sector.ok = std::memcmp(reinterpret_cast<const void*>(XIP_BASE + sector.offset),
                            sector.data, FLASH_SECTOR_SIZE) == 0;
}
}

bool qspi_rom_program(void*, uint32_t offset, const uint8_t* data, uint32_t size) {
    snes_bus_poll_presence();
    if (!rom_writes_allowed() || !snes_bus_usb_mode() || !data || size != FLASH_SECTOR_SIZE ||
        offset % FLASH_SECTOR_SIZE != 0 || size > fx3_qspi::layout().rom_size ||
        offset > fx3_qspi::layout().rom_size - size)
        return false;
    if (!qspi_bus_try_acquire())
        return false;
    if (std::memcmp(reinterpret_cast<const void*>(XIP_BASE + fx3_qspi::layout().rom_offset + offset),
                    data, size) == 0) {
        qspi_bus_release();
        return snes_bus_usb_mode();
    }
#if SUPERFX3_AOT
    fx3_aot_rom_changed();
#endif
    RomSector sector{fx3_qspi::layout().rom_offset + offset, data, false};
    const bool ok = flash_safe_execute(program_sector, &sector, 1000) == PICO_OK && sector.ok;
    qspi_bus_release();
    snes_bus_poll_presence();
    return ok && snes_bus_usb_mode();
}

uint32_t qspi_rom_capacity(void*) { return fx3_qspi::layout().rom_size; }
