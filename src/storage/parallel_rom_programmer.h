/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/// Non-destructive observations used to distinguish bus faults from flash geometry failures.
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

    /// Combines pull-bias observations into one suspect data-bit mask.
    uint8_t dq_mismatch() const;
    /// Distinguishes invalid CFI data from demonstrated electrical continuity faults.
    bool failed(bool valid_signature) const;
};

/// Native device continuity result, separate from generic pad checks.
enum class NorDieContinuity : uint8_t {
    NotIdentified, Unsupported, StatusFailed, PatternFailed, Passed
};

/// Isolated byte-wide bus and timing callbacks for the NOR command engine.
struct ParallelRomBus {
    void* context;
    uint8_t (*read)(void* context, uint32_t address);
    void (*write)(void* context, uint32_t address, uint8_t data);
    uint64_t (*time_us)(void* context);
    void (*service)(void* context);
    void (*delay_us)(void* context, uint32_t us) = nullptr;
    /// Optional pad-level evidence collected before exiting CFI mode.
    ParallelRomContinuity (*check_continuity)(void* context) = nullptr;
    bool (*available)(void* context) = nullptr;
};

/// JEDEC manufacturer and extended device identifier bytes.
struct ParallelRomId {
    uint8_t manufacturer;
    uint8_t device_code_1;
    uint8_t device_code_2;
    uint8_t device_code_3;
};

/// Bounded CFI probe outcomes used by startup fault reporting.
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

/// Raw evidence retained for diagnosing failed NOR initialization.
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
    uint8_t region = 0;                                                 ///< Index of the descriptor being validated.
    uint32_t sector_size = 0;
    uint32_t sector_count = 0;
};

/// Maps probe outcomes to concise user-facing failure reasons.
const char* parallel_rom_probe_message(ParallelRomProbeStatus status);

/// Physical erase boundary used to preserve neighboring flash data.
struct ParallelRomSector {
    uint32_t base;                                                      ///< Physical byte address of the erase sector.
    uint32_t size;                                                      ///< Physical erase-sector size in bytes.
};

/// Geometry-aware AMD command engine; does not own the console bus.
class ParallelRomProgrammer {
public:
    static constexpr uint32_t MIN_CAPACITY = 1u * 1024u * 1024u;
    static constexpr uint32_t MAX_CAPACITY = 16u * 1024u * 1024u;
    static constexpr uint32_t MIN_SECTOR_SIZE = 4u * 1024u;             ///< USB allocation page.
    static constexpr uint32_t MAX_SECTOR_SIZE = 128u * 1024u;           ///< SRAM cache capacity.
    static constexpr uint8_t MAX_ERASE_REGIONS = 8;

    /// Binds an isolated bus without issuing any write commands.
    explicit ParallelRomProgrammer(const ParallelRomBus& bus);

    /// Restores read-array mode after probe or failed command.
    void reset() const;
    /// Reads JEDEC identifiers and restores normal array mode.
    ParallelRomId read_id() const;
    /// Validates CFI geometry and continuity without erasing or programming.
    bool probe();
    /// Compatibility entry point for the bounded geometry probe.
    bool is_supported_device() { return probe(); }
    /// Returns the verified capacity in bytes; zero before a successful probe.
    uint32_t capacity() const { return capacity_; }
    /// Retains diagnostic evidence even if geometry validation fails.
    const ParallelRomProbeInfo& probe_info() const { return probe_info_; }
    /// Finds the real erase boundary for a byte address.
    bool sector_at(uint32_t address, ParallelRomSector& sector) const;
    /// Erases only with valid geometry and exclusive write permission.
    bool erase_chip(uint64_t timeout_us = 180000000u) const;
    /// Erases the containing physical sector, never an assumed fixed-size block.
    bool erase_sector(uint32_t address, uint64_t timeout_us = 2000000u) const;
    /// Programs and verifies one byte while write permission remains valid.
    bool program_byte(uint32_t address, uint8_t data,
                      uint64_t timeout_us = 1000u) const;
    /// Checks the requested range without modifying flash.
    bool verify(uint32_t address, const uint8_t* data, size_t size) const;

private:
    /// Checks bus ownership before issuing further commands.
    bool available() const { return !bus_.available || bus_.available(bus_.context); }
    /// Bounds status polling so a failed device cannot hang startup or upload.
    bool wait_ready(uint32_t address, uint8_t expected, uint64_t timeout_us) const;
    /// Issues one byte-wide NOR command through the isolated backend.
    void command(uint32_t address, uint8_t data) const;
    /// Allows command settling without assuming a particular host clock.
    void delay_us(uint32_t us) const;
    /// Uses native non-destructive patterns only on identified compatible devices.
    bool check_die_continuity();

    /// Contiguous run of identical sectors in the physical CFI geometry.
    struct EraseRegion {
        uint32_t base;                                                  ///< Start of this contiguous erase region.
        uint32_t size;                                                  ///< Size of each physical sector.
        uint32_t count;                                                 ///< Number of sectors in this region.
    };

    ParallelRomBus bus_;
    uint32_t capacity_ = 0;
    uint8_t region_count_ = 0;
    EraseRegion regions_[MAX_ERASE_REGIONS]{};
    ParallelRomProbeInfo probe_info_{};
};
