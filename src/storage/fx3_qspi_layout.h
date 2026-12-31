/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <stdint.h>

namespace fx3_qspi {

constexpr uint32_t KIB = 1024u;
constexpr uint32_t MIB = 1024u * KIB;
constexpr uint32_t FLASH_PAGE_SIZE = 256u;
constexpr uint32_t FLASH_SECTOR_SIZE = 4u * KIB;
constexpr uint32_t MAX_PHYSICAL_SIZE = 32u * MIB;
constexpr uint32_t MAX_XIP_SIZE = 16u * MIB;
constexpr uint32_t SAVE_SLOT_SIZE = 132u * KIB;
constexpr uint32_t MIN_FLASH_SIZE = 512u * KIB;

/// Sector-aligned partition boundaries for one fitted QSPI/NOR combination.
struct Layout {
    uint32_t physical_size;
    uint32_t flash_size;
    uint32_t nor_size;
    uint32_t firmware_size;
    uint32_t save_offset;
    uint32_t save_size;
    uint32_t rom_offset;
    uint32_t rom_size;

    /// Reject impossible layouts before any partition can be accessed.
    constexpr bool valid() const {
        return physical_size >= MIN_FLASH_SIZE && physical_size <= MAX_PHYSICAL_SIZE &&
            !(physical_size & (physical_size - 1u)) && nor_size >= MIB &&
            nor_size <= MAX_XIP_SIZE && !(nor_size & (nor_size - 1u)) &&
            flash_size <= physical_size && flash_size <= MAX_XIP_SIZE &&
            firmware_size == save_offset && save_size >= 2u * SAVE_SLOT_SIZE &&
            rom_offset == save_offset + save_size && rom_offset + rom_size == flash_size &&
            rom_size > 0 && rom_size <= nor_size &&
            !(rom_offset % FLASH_SECTOR_SIZE) && !(save_offset % FLASH_SECTOR_SIZE) &&
            !(flash_size % FLASH_SECTOR_SIZE);
    }
};

/// Keeps firmware and two atomic save slots safe; puts the largest possible ROM at the end of XIP.
constexpr Layout make_layout(uint32_t physical_size, uint32_t nor_size,
                             uint32_t xip_limit = MAX_XIP_SIZE) {
    const uint32_t addressable = physical_size < MAX_XIP_SIZE ? physical_size : MAX_XIP_SIZE;
    const uint32_t flash = addressable < xip_limit ? addressable : xip_limit;
    const uint32_t firmware = flash >= 2u * MIB ? 496u * KIB : 128u * KIB;
    const uint32_t minimum = flash >= 2u * MIB ? MIB : firmware + 2u * SAVE_SLOT_SIZE;
    if (flash <= minimum)
        return {};
    const uint32_t available = flash - minimum;
    const uint32_t rom = nor_size < available ? nor_size : available;
    const uint32_t offset = flash - rom;
    return {physical_size, flash, nor_size, firmware, firmware, offset - firmware, offset, rom};
}

// Preserve the original 4 MiB image and journal ABI for the default assembly.
constexpr Layout DEFAULT_LAYOUT = make_layout(4u * MIB, 8u * MIB);
static_assert(DEFAULT_LAYOUT.valid() && DEFAULT_LAYOUT.rom_offset == MIB);
constexpr uint32_t FLASH_SIZE = DEFAULT_LAYOUT.flash_size;
constexpr uint32_t FIRMWARE_OFFSET = 0u;
constexpr uint32_t FIRMWARE_SIZE = DEFAULT_LAYOUT.firmware_size;
constexpr uint32_t SAVE_OFFSET = DEFAULT_LAYOUT.save_offset;
constexpr uint32_t SAVE_SIZE = DEFAULT_LAYOUT.save_size;
constexpr uint32_t FX_CODE_OFFSET = DEFAULT_LAYOUT.rom_offset;
constexpr uint32_t FX_CODE_SIZE = DEFAULT_LAYOUT.rom_size;

// Set once before either core or the USB loader can access persistent storage.
#ifdef SUPERFX3_TEST
inline Layout active_layout = DEFAULT_LAYOUT;
#else
inline Layout active_layout{};
#endif

/// Provides the shared partition descriptor without independently recomputing offsets.
inline const Layout& layout() { return active_layout; }

/// Applies the detected geometry before startup enables storage users.
inline bool configure(uint32_t physical_size, uint32_t nor_size, uint32_t xip_limit) {
    const Layout candidate = make_layout(physical_size, nor_size, xip_limit);
    if (!candidate.valid())
        return false;
    active_layout = candidate;
    return true;
}

} // namespace fx3_qspi
