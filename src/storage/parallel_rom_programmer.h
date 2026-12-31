/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

struct ParallelRomContinuity {
    bool checked = false;
    uint8_t idle_down = 0;
    uint8_t idle_up = 0;
    uint8_t selected_down[3]{};
    uint8_t selected_up[3]{};
    uint32_t address_mismatch = 0;
    uint8_t write_data_mismatch = 0;
    uint8_t control_mismatch = 0;
    bool reset_low = false;

    uint8_t dq_mismatch() const;
    bool failed(bool valid_signature) const;
};

enum class NorDieContinuity : uint8_t {
    NotIdentified, Unsupported, StatusFailed, PatternFailed, Passed
};

struct ParallelRomBus {
    void* context;
    uint8_t (*read)(void* context, uint32_t address);
    void (*write)(void* context, uint32_t address, uint8_t data);
    uint64_t (*time_us)(void* context);
    void (*service)(void* context);
    void (*delay_us)(void* context, uint32_t us) = nullptr;
    ParallelRomContinuity (*check_continuity)(void* context) = nullptr;
    bool (*available)(void* context) = nullptr;
};

struct ParallelRomId {
    uint8_t manufacturer;
    uint8_t device_code_1;
    uint8_t device_code_2;
    uint8_t device_code_3;
};

enum class ParallelRomProbeStatus : uint8_t {
    NotProbed,
    NoCfiSignature,
    ContinuityFailed,
    UnsupportedCommandSet,
    UnsupportedCapacity,
    InvalidRegionCount,
    UnsupportedSectorSize,
    InconsistentGeometry,
    UnalignedGeometry,
    Ready,
};

struct ParallelRomProbeInfo {
    ParallelRomProbeStatus status = ParallelRomProbeStatus::NotProbed;
    uint8_t signature[3]{};
    ParallelRomId jedec_id{};
    bool jedec_attempted = false;
    ParallelRomContinuity continuity{};
    NorDieContinuity die_continuity = NorDieContinuity::NotIdentified;
    uint8_t status_before = 0;
    uint8_t status_after = 0;
    bool header_read = false;
    bool region_read = false;
    uint16_t command_set = 0;
    uint8_t capacity_power = 0;
    uint8_t region_count = 0;
    uint8_t region = 0; ///< Index of the descriptor being validated.
    uint32_t sector_size = 0;
    uint32_t sector_count = 0;
};

const char* parallel_rom_probe_message(ParallelRomProbeStatus status);

struct ParallelRomSector {
    uint32_t base; ///< Physical byte address of the erase sector.
    uint32_t size; ///< Physical erase-sector size in bytes.
};

class ParallelRomProgrammer {
public:
    static constexpr uint32_t MIN_CAPACITY = 1u * 1024u * 1024u;
    static constexpr uint32_t MAX_CAPACITY = 16u * 1024u * 1024u;
    static constexpr uint32_t MIN_SECTOR_SIZE = 4u * 1024u; ///< USB allocation page.
    static constexpr uint32_t MAX_SECTOR_SIZE = 128u * 1024u; ///< SRAM cache capacity.
    static constexpr uint8_t MAX_ERASE_REGIONS = 8;

    explicit ParallelRomProgrammer(const ParallelRomBus& bus);

    void reset() const;
    ParallelRomId read_id() const;
    bool probe();
    bool is_supported_device() { return probe(); }
    uint32_t capacity() const { return capacity_; }
    const ParallelRomProbeInfo& probe_info() const { return probe_info_; }
    bool sector_at(uint32_t address, ParallelRomSector& sector) const;
    bool erase_chip(uint64_t timeout_us = 180000000u) const;
    bool erase_sector(uint32_t address, uint64_t timeout_us = 2000000u) const;
    bool program_byte(uint32_t address, uint8_t data,
                      uint64_t timeout_us = 1000u) const;
    bool verify(uint32_t address, const uint8_t* data, size_t size) const;

private:
    bool available() const { return !bus_.available || bus_.available(bus_.context); }
    bool wait_ready(uint32_t address, uint8_t expected, uint64_t timeout_us) const;
    void command(uint32_t address, uint8_t data) const;
    void delay_us(uint32_t us) const;
    bool check_die_continuity();

    struct EraseRegion {
        uint32_t base; ///< Start of this contiguous erase region.
        uint32_t size; ///< Size of each physical sector.
        uint32_t count; ///< Number of sectors in this region.
    };

    ParallelRomBus bus_;
    uint32_t capacity_ = 0;
    uint8_t region_count_ = 0;
    EraseRegion regions_[MAX_ERASE_REGIONS]{};
    ParallelRomProbeInfo probe_info_{};
};
