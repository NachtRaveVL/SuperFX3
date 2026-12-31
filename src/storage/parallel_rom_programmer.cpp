/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#include "parallel_rom_programmer.h"
#include "rom_write_policy.h"

namespace {
constexpr uint32_t UNLOCK_AAA = 0x000AAAu;
constexpr uint32_t UNLOCK_555 = 0x000555u;

constexpr uint8_t CMD_RESET = 0xF0;
constexpr uint8_t CMD_AUTOSELECT = 0x90;
constexpr uint8_t CMD_PROGRAM = 0xA0;
constexpr uint8_t CMD_ERASE_SETUP = 0x80;
constexpr uint8_t CMD_CHIP_ERASE = 0x10;
constexpr uint8_t CMD_SECTOR_ERASE = 0x30;
constexpr uint8_t CMD_CFI_QUERY = 0x98;
constexpr uint8_t CMD_STATUS_READ = 0x70;
constexpr uint8_t CMD_STATUS_CLEAR = 0x71;
constexpr uint8_t CFI_SIGNATURE[]{'Q', 'R', 'Y'};
// Conservative command-mode settling guards, not flash access timings
// or hardware reset delays. Used only for reset/identification commands.
constexpr uint32_t RESET_COMMAND_SETTLE_US = 50;
constexpr uint32_t MODE_ENTRY_SETTLE_US = 10;

constexpr uint8_t DQ7 = 0x80;
constexpr uint8_t DQ5 = 0x20;
}

uint8_t ParallelRomContinuity::dq_mismatch() const {
    uint8_t mask = static_cast<uint8_t>(idle_down | static_cast<uint8_t>(~idle_up));
    for (unsigned i = 0; i < 3; ++i)
        mask = static_cast<uint8_t>(mask | (selected_down[i] ^ selected_up[i]));
    return mask;
}

bool ParallelRomContinuity::failed(bool valid_signature) const {
    if (!checked)
        return false;
    if (dq_mismatch() || address_mismatch || write_data_mismatch || control_mismatch || reset_low)
        return true;
    if (valid_signature)
        for (unsigned i = 0; i < 3; ++i)
            if (selected_down[i] != CFI_SIGNATURE[i] || selected_up[i] != CFI_SIGNATURE[i])
                return true;
    return false;
}

const char* parallel_rom_probe_message(ParallelRomProbeStatus status) {
    switch (status) {
    case ParallelRomProbeStatus::NotProbed: return "NOR has not been probed";
    case ParallelRomProbeStatus::ContinuityFailed: return "NOR continuity check failed";
    case ParallelRomProbeStatus::NoCfiSignature: return "No valid CFI QRY signature";
    case ParallelRomProbeStatus::UnsupportedCommandSet: return "Unsupported CFI command set";
    case ParallelRomProbeStatus::UnsupportedCapacity: return "Unsupported NOR capacity";
    case ParallelRomProbeStatus::InvalidRegionCount: return "Invalid/unsupported CFI erase-region count";
    case ParallelRomProbeStatus::UnsupportedSectorSize: return "Unsupported CFI erase-sector size";
    case ParallelRomProbeStatus::InconsistentGeometry: return "CFI erase regions do not match capacity";
    case ParallelRomProbeStatus::UnalignedGeometry: return "CFI erase-sector alignment unsupported";
    case ParallelRomProbeStatus::Ready: return "CFI geometry valid";
    }
    return "Unknown NOR probe status";
}

ParallelRomProgrammer::ParallelRomProgrammer(const ParallelRomBus& bus) : bus_(bus) {}

void ParallelRomProgrammer::command(uint32_t address, uint8_t data) const {
    bus_.write(bus_.context, address, data);
}

void ParallelRomProgrammer::delay_us(uint32_t us) const {
    if (bus_.delay_us)
        bus_.delay_us(bus_.context, us);
}

void ParallelRomProgrammer::reset() const {
    command(0, CMD_RESET);
    delay_us(RESET_COMMAND_SETTLE_US);
}

ParallelRomId ParallelRomProgrammer::read_id() const {
    command(UNLOCK_AAA, 0xAA);
    command(UNLOCK_555, 0x55);
    command(UNLOCK_AAA, CMD_AUTOSELECT);
    delay_us(MODE_ENTRY_SETTLE_US);

    // AMD-compatible x8 autoselect locations (S29GL064S Table 25).
    const ParallelRomId id {
        bus_.read(bus_.context, 0x000000u),
        bus_.read(bus_.context, 0x000002u),
        bus_.read(bus_.context, 0x00001Cu),
        bus_.read(bus_.context, 0x00001Eu),
    };
    reset();
    return id;
}

bool ParallelRomProgrammer::check_die_continuity() {
    // GL064S and GL064N share JEDEC IDs; the caller also checks PRI technology.
    probe_info_.jedec_attempted = true;
    const auto id = probe_info_.jedec_id = read_id();
    if (id.manufacturer != 0x01 || id.device_code_1 != 0x7E ||
        !((id.device_code_2 == 0x0C && id.device_code_3 == 0x01) ||
          (id.device_code_2 == 0x10 && id.device_code_3 <= 0x01))) {
        probe_info_.die_continuity = NorDieContinuity::Unsupported;
        return true;
    }
    // S29GL064S, 001-98286, x8 Continuity Check.
    command(UNLOCK_AAA, CMD_STATUS_CLEAR);
    delay_us(MODE_ENTRY_SETTLE_US);
    command(UNLOCK_AAA, CMD_STATUS_READ);
    delay_us(MODE_ENTRY_SETTLE_US);
    probe_info_.status_before = bus_.read(bus_.context, 0);
    if (probe_info_.status_before != 0x80u) {
        probe_info_.die_continuity = NorDieContinuity::StatusFailed;
        reset();
        return false;
    }
    command(0x5554ABu, 0xFF);
    command(0x2AAB54u, 0x00);
    command(UNLOCK_AAA, CMD_STATUS_READ);
    delay_us(MODE_ENTRY_SETTLE_US);
    probe_info_.status_after = bus_.read(bus_.context, 0);
    reset();
    const bool passed = probe_info_.status_after == 0x81u;
    probe_info_.die_continuity = passed ? NorDieContinuity::Passed : NorDieContinuity::PatternFailed;
    return passed;
}

bool ParallelRomProgrammer::probe() {
    capacity_ = 0;
    region_count_ = 0;
    probe_info_ = {};
    reset();
    command(0xAAu, CMD_CFI_QUERY);
    delay_us(MODE_ENTRY_SETTLE_US);

    // CFI offsets are word addresses; this board operates in x8 mode.
    const auto read8 = [this](uint32_t offset) {
        return bus_.read(bus_.context, offset * 2u);
    };
    const auto read16 = [&read8](uint32_t offset) {
        const uint16_t lo = read8(offset);
        return static_cast<uint16_t>(lo | (static_cast<uint16_t>(read8(offset + 1u)) << 8));
    };
    const auto reject = [this](ParallelRomProbeStatus status) {
        probe_info_.status = status;
        reset();
        return false;
    };

    for (uint32_t i = 0; i < 3; ++i)
        probe_info_.signature[i] = read8(0x10u + i);
    const bool valid_signature = probe_info_.signature[0] == 'Q' &&
        probe_info_.signature[1] == 'R' && probe_info_.signature[2] == 'Y';
    if (bus_.check_continuity)
        probe_info_.continuity = bus_.check_continuity(bus_.context);
    if (!valid_signature) {
        reset();
        probe_info_.jedec_attempted = true;
        probe_info_.jedec_id = read_id();
        probe_info_.status = ParallelRomProbeStatus::NoCfiSignature;
        return false;
    }
    if (probe_info_.continuity.failed(true))
        return reject(ParallelRomProbeStatus::ContinuityFailed);
    probe_info_.header_read = true;
    const uint16_t command_set = probe_info_.command_set = read16(0x13u);
    const uint8_t size_power = probe_info_.capacity_power = read8(0x27u);
    const uint8_t count = probe_info_.region_count = read8(0x2Cu);
    if (command_set != 2u)
        return reject(ParallelRomProbeStatus::UnsupportedCommandSet);
    if (size_power < 20u || size_power > 24u)
        return reject(ParallelRomProbeStatus::UnsupportedCapacity);
    if (!count || count > MAX_ERASE_REGIONS)
        return reject(ParallelRomProbeStatus::InvalidRegionCount);

    const uint32_t capacity = 1u << size_power;
    uint32_t total = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t offset = 0x2Du + 4u * i;
        const uint32_t sectors = static_cast<uint32_t>(read16(offset)) + 1u;
        const uint32_t size = static_cast<uint32_t>(read16(offset + 2u)) * 256u;
        probe_info_.region_read = true;
        probe_info_.region = static_cast<uint8_t>(i);
        probe_info_.sector_size = size;
        probe_info_.sector_count = sectors;

        // Cache and mapped-ROM representatives operate on 4 KiB pages. Never
        // accept geometry that would require an oversized cache or partial page.
        if (size < MIN_SECTOR_SIZE || size > MAX_SECTOR_SIZE ||
            (size & (size - 1u)))
            return reject(ParallelRomProbeStatus::UnsupportedSectorSize);
        if (sectors > (capacity - total) / size)
            return reject(ParallelRomProbeStatus::InconsistentGeometry);
        regions_[i] = {0u, size, sectors};
        total += sectors * size;
    }
    if (total != capacity)
        return reject(ParallelRomProbeStatus::InconsistentGeometry);

    const bool mixed = count == 2u && regions_[0].size != regions_[1].size;
    bool native_continuity = false;
    if (mixed || size_power == 23u) {
        const uint16_t primary = read16(0x15u);
        if (primary && primary != 0xFFFFu &&
            read8(primary) == 'P' && read8(primary + 1u) == 'R' &&
            read8(primary + 2u) == 'I') {
            if (mixed) {
                const uint8_t boot = read8(primary + 0x0Fu);
                if ((boot == 3u && regions_[0].size < regions_[1].size) ||
                    (boot == 2u && regions_[0].size > regions_[1].size)) {
                    const EraseRegion first = regions_[0];
                    regions_[0] = regions_[1];
                    regions_[1] = first;
                }
            }
            // PRI + 5: 65 nm MirrorBit, not legacy 110 nm GL-N.
            native_continuity = size_power == 23u && (read8(primary + 5u) & 0xFCu) == 0x20u;
        }
    }

    // All sectors must be naturally aligned so the mapping install's half-
    // capacity and 4 MiB phase boundaries cannot split an erase sector.
    uint32_t base = 0;
    for (uint32_t i = 0; i < count; ++i) {
        auto& region = regions_[i];
        if (base & (region.size - 1u)) {
            probe_info_.region = static_cast<uint8_t>(i);
            probe_info_.sector_size = region.size;
            probe_info_.sector_count = region.count;
            return reject(ParallelRomProbeStatus::UnalignedGeometry);
        }
        region.base = base;
        base += region.count * region.size;
    }

    reset();
    if (native_continuity) {
        if (!check_die_continuity()) {
            probe_info_.status = ParallelRomProbeStatus::ContinuityFailed;
            return false;
        }
    } else {
        probe_info_.die_continuity = NorDieContinuity::Unsupported;
    }
    capacity_ = capacity;
    region_count_ = count;
    probe_info_.status = ParallelRomProbeStatus::Ready;
    return true;
}

bool ParallelRomProgrammer::sector_at(uint32_t address, ParallelRomSector& sector) const {
    if (address >= capacity_)
        return false;
    for (uint32_t i = 0; i < region_count_; ++i) {
        const auto& region = regions_[i];
        if (address >= region.base && address - region.base < region.count * region.size) {
            sector = {region.base + ((address - region.base) & ~(region.size - 1u)),
                      region.size};
            return true;
        }
    }
    return false;
}

bool ParallelRomProgrammer::wait_ready(uint32_t address, uint8_t expected,
                                       uint64_t timeout_us) const {
    const uint64_t start = bus_.time_us(bus_.context);
    while (available() && bus_.time_us(bus_.context) - start <= timeout_us) {
        uint8_t status = bus_.read(bus_.context, address);
        if (((status ^ expected) & DQ7) == 0)
            return true;

        if (status & DQ5) {
            // DQ5 can rise at the same instant that the operation completes.
            status = bus_.read(bus_.context, address);
            return ((status ^ expected) & DQ7) == 0;
        }
        if (bus_.service)
            bus_.service(bus_.context);
    }
    return false;
}

bool ParallelRomProgrammer::erase_chip(uint64_t timeout_us) const {
    if (!rom_writes_allowed() || !capacity_ || !available())
        return false;
    command(UNLOCK_AAA, 0xAA);
    command(UNLOCK_555, 0x55);
    command(UNLOCK_AAA, CMD_ERASE_SETUP);
    command(UNLOCK_AAA, 0xAA);
    command(UNLOCK_555, 0x55);
    command(UNLOCK_AAA, CMD_CHIP_ERASE);
    const bool ok = wait_ready(0, 0xFF, timeout_us);
    if (!ok)
        reset();
    return ok;
}

bool ParallelRomProgrammer::erase_sector(uint32_t address, uint64_t timeout_us) const {
    ParallelRomSector sector{};
    if (!rom_writes_allowed() || !available() || !sector_at(address, sector))
        return false;
    address = sector.base;
    command(UNLOCK_AAA, 0xAA);
    command(UNLOCK_555, 0x55);
    command(UNLOCK_AAA, CMD_ERASE_SETUP);
    command(UNLOCK_AAA, 0xAA);
    command(UNLOCK_555, 0x55);
    command(address, CMD_SECTOR_ERASE);
    const bool ok = wait_ready(address, 0xFF, timeout_us);
    if (!ok)
        reset();
    return ok;
}

bool ParallelRomProgrammer::program_byte(uint32_t address, uint8_t data,
                                         uint64_t timeout_us) const {
    if (!rom_writes_allowed() || !available() || !capacity_ || address >= capacity_)
        return false;
    if (data == 0xFF)
        return bus_.read(bus_.context, address) == 0xFF;

    command(UNLOCK_AAA, 0xAA);
    command(UNLOCK_555, 0x55);
    command(UNLOCK_AAA, CMD_PROGRAM);
    command(address, data);
    const bool ok = wait_ready(address, data, timeout_us);
    if (!ok)
        reset();
    return ok && bus_.read(bus_.context, address) == data;
}

bool ParallelRomProgrammer::verify(uint32_t address, const uint8_t* data,
                                   size_t size) const {
    if (!data || !capacity_ || address > capacity_ || size > capacity_ - address)
        return false;
    for (size_t index = 0; index < size; ++index) {
        if (!available() || bus_.read(bus_.context, address + static_cast<uint32_t>(index)) != data[index])
            return false;
        if (bus_.service && (index & 0xFFu) == 0)
            bus_.service(bus_.context);
    }
    return true;
}
