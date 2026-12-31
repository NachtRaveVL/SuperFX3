/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "parallel_rom_programmer.h"
#include "snes_rom_layout.h"
#include "usb_rom_volume.h"

/// USB installation phases and terminal outcomes.
enum class SnesRomInstallStatus : uint8_t {
    Idle,
    Receiving,
    Ready,
    Programming,
    Complete,
    InvalidFile,
    UnsupportedFlash,
    FlashError,
    Aborted,
};

/// Platform ownership and storage callbacks keeping the installer independent of GPIO.
struct SnesRomInstallHooks {
    void* context;
    bool (*usb_mode)(void* context);
    void (*busy_irq)(void* context, bool asserted);
    void (*service)(void* context);
    bool (*program_fx)(void* context, uint32_t offset, const uint8_t* data, uint32_t size) = nullptr;
    /// Returns the available ROM prefix capacity in bytes.
    uint32_t (*fx_capacity)(void* context) = nullptr;
};

/// Stages uploads and verifies destinations before allowing console access.
class SnesRomInstaller {
public:
    /// Binds flash and platform hooks without modifying storage.
    SnesRomInstaller(const ParallelRomBus& bus, const SnesRomInstallHooks& hooks);

    /// Validates CFI geometry and continuity without erasing or programming.
    bool probe();
    /// Claims the standalone upload session before staging can erase NOR.
    bool begin(UsbRomFileType type);
    /// Accepts a bounded upload fragment into the staging plan.
    bool stage(uint32_t file_offset, const uint8_t* data, size_t size);
    /// Reconstructs host-visible file bytes without a full RAM copy.
    uint8_t read(uint32_t file_offset) const;
    /// Freezes the upload order and length for installation.
    void finish(uint32_t file_size);
    /// Freezes the upload order and length for installation.
    bool finish(UsbRomFileType type, uint32_t file_size,
                const uint16_t* pages, uint32_t page_count);
    /// Commits dirty staging data at its actual erase-sector boundary.
    bool flush();
    /// Stops writes and restores array mode when ownership is lost.
    void abort();
    /// Verifies the completed upload and commits its physical map.
    bool process();

    /// Exposes the terminal installer result to USB service.
    SnesRomInstallStatus status() const { return status_; }
    /// Returns the staged file size in bytes.
    uint32_t file_size() const { return file_size_; }
    /// Returns the verified capacity in bytes; zero before a successful probe.
    uint32_t capacity() const { return capacity_; }
    /// Retains diagnostic evidence even if geometry validation fails.
    const ParallelRomProbeInfo& probe_info() const { return parallel_rom_.probe_info(); }
    /// Reads verified installed metadata, including raw physical images.
    SnesRomInfo installed_info() const {
        return type_ == UsbRomFileType::Raw ?
            snes_rom_installed_info({bus_.context, bus_.read}) : installed_info_;
    }
    /// Provides the map needed before connecting console translators.
    SnesRomMap installed_map() const { return installed_info().map; }

private:
    static constexpr uint32_t MIB = 1024u * 1024u;
    static constexpr uint32_t PAGE_SIZE = 4096u;
    static_assert(PAGE_SIZE == ParallelRomProgrammer::MIN_SECTOR_SIZE, "Sector geometry must be page aligned");
    static constexpr uint32_t MAX_SOURCE_PAGES = (8u * MIB) / PAGE_SIZE;

    /// Adapts staged storage to the ROM header detector.
    static uint8_t read_source(void* context, uint32_t offset);
    /// Checks that the upload still has exclusive standalone ownership.
    bool active() const;
    /// Preserves already staged bytes when writes revisit an erase sector.
    bool load_staging_sector(uint32_t address);
    /// Stages fragments within NOR and bounded overflow SRAM.
    bool write_staged(uint32_t offset, const uint8_t* data, size_t size);
    /// Resolves staged bytes before committing the final physical map.
    uint8_t read_staged(uint32_t offset) const;
    /// Reorders fragmented FAT pages without losing source bytes.
    bool materialize_upload();
    /// Moves overlapping source bytes in the safe traversal direction.
    bool copy_to_temp(uint32_t source_offset, uint32_t size,
                      uint32_t destination, bool descending);
    /// Resolves canonical bytes while their NOR source is still available.
    bool read_install_source(const SnesRomInfo& info, uint32_t offset,
                             uint8_t& value) const;
    /// Rejects conflicting physical aliases before final mapping.
    bool mapping_fits(const SnesRomInfo& info);
    /// Preserves source bytes until a complete erase-sector image is assembled.
    bool program_sector(const ParallelRomSector& sector, const SnesRomInfo& info);
    /// Uses erase boundaries and traversal order to protect unconsumed source data.
    bool program_range(uint32_t begin, uint32_t end, bool descending,
                       const SnesRomInfo& info);
    /// Verifies NOR before mirroring its canonical bytes to QSPI.
    bool install(const SnesRomInfo& info);
    /// Checks full-device upload length and continued standalone ownership.
    bool verify_raw() const;
    /// Mirrors verified canonical bytes through the final NOR representatives.
    bool mirror_rom(const SnesRomInfo& info, bool raw);
    /// Records physical aliases for canonical USB readback after installation.
    void build_representatives(const SnesRomInfo& info);
    /// Updates the programming IRQ only when the busy state changes.
    void set_busy(bool busy);
    /// Latches the terminal outcome and releases the programming owner.
    void fail(SnesRomInstallStatus status);

    ParallelRomProgrammer parallel_rom_;
    ParallelRomBus bus_;
    SnesRomInstallHooks hooks_;
    SnesRomInstallStatus status_ = SnesRomInstallStatus::Idle;
    UsbRomFileType type_ = UsbRomFileType::Sfc;
    bool busy_ = false;
    uint32_t file_size_ = 0;
    uint32_t capacity_ = 0;
    SnesRomInfo installed_info_{};
    uint16_t representative_[MAX_SOURCE_PAGES]{}; // Physical 4 KiB page indices.
    // Each bit represents a 4 KiB physical page. Set all pages belonging to a
    // verified erase sector; this is safe for mixed-sector geometries.
    uint8_t erased_pages_[ParallelRomProgrammer::MAX_CAPACITY / PAGE_SIZE / 8u]{};
    uint8_t final_pages_[ParallelRomProgrammer::MAX_CAPACITY / PAGE_SIZE / 8u]{};
    uint8_t copier_header_[512]{};
    uint8_t sector_buffer_[ParallelRomProgrammer::MAX_SECTOR_SIZE]{};
    uint8_t spill_[UsbRomVolume::MAX_STAGING_PAGES * PAGE_SIZE -
                   ParallelRomProgrammer::MAX_CAPACITY]{};
    uint8_t swap_[2][PAGE_SIZE]{};
    uint16_t upload_pages_[UsbRomVolume::MAX_STAGING_PAGES]{};
    uint32_t upload_page_count_ = 0;
    uint32_t staging_sector_ = 0xFFFFFFFFu;
    uint32_t staging_size_ = 0;                                         ///< Actual cached erase-sector size.
    bool staging_dirty_ = false;
};
