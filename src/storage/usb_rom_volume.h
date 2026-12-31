/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/// Upload formats selected from the final directory entry.
enum class UsbRomFileType : uint8_t {
    Sfc,
    Smc,
    Raw,
};

/// Staging callbacks separating FAT emulation from flash installation.
struct UsbRomSink {
    void* context;
    // Begin block staging before directory metadata exists. Type is selected at eject.
    bool (*begin)(void* context, UsbRomFileType type, uint32_t start_cluster);
    bool (*write)(void* context, uint32_t file_offset, const uint8_t* data, size_t size);
    uint8_t (*read)(void* context, uint32_t file_offset);
    bool (*complete)(void* context, UsbRomFileType type, uint32_t file_size,
                     const uint16_t* pages, uint32_t page_count);
    bool (*flush)(void* context);
};

/// Virtual FAT disk for one ROM upload or read-only diagnostics.
class UsbRomVolume {
public:
    static constexpr uint32_t BLOCK_SIZE = 512;
    static constexpr uint32_t MAX_CAPACITY = 16u * 1024u * 1024u;
    static constexpr uint32_t MAX_SOURCE_OVERHEAD = 512u + 256u;
    static constexpr uint32_t MAX_FILE_SIZE = MAX_CAPACITY + MAX_SOURCE_OVERHEAD;
    static constexpr uint32_t PAGE_SIZE = 4096;
    static constexpr uint32_t MAX_STAGING_PAGES = MAX_CAPACITY / PAGE_SIZE + 4u;
    static constexpr uint32_t FIRST_UPLOAD_BLOCK = 89;
    // Four RAM spill pages also leave room for host-created filesystem metadata
    // alongside a full device image. Never advertise unstorable data sectors.
    static constexpr uint32_t MAX_BLOCK_COUNT = FIRST_UPLOAD_BLOCK + MAX_STAGING_PAGES * 8u;

    /// Binds the virtual disk to a streaming sink without allocating ROM storage.
    explicit UsbRomVolume(const UsbRomSink& sink);
    /// Seeds per-mount FAT identity to prevent stale host volume metadata.
    void seed_serial(uint32_t seed) { serial_ = seed; }
    /// Rebuilds FAT geometry to match the verified NOR capacity.
    void set_capacity(uint32_t capacity);
    /// Mount a virtual read-only diagnostic volume; text must outlive the mount.
    void set_fault(const char* diagnostic, bool locked = false);
    /// Prevents any sink operation when diagnostics are mounted.
    bool read_only() const { return fault_readme_ != nullptr; }
    /// Clears host FAT state and rotates the per-mount serial.
    void reset();
    /// Serves virtual FAT sectors without accessing the upload sink in fault mode.
    bool read(uint32_t lba, uint8_t* data, size_t size) const;
    /// Rejects writes outside valid disk bounds or after ejection.
    bool write(uint32_t lba, const uint8_t* data, size_t size);
    /// Flushes staged data before acknowledging host cache synchronization.
    bool flush();
    /// Commits the host directory and page order before installation.
    bool eject();
    /// Prevents host writes after the completed upload was handed off.
    bool ejected() const { return completion_sent_; }
    /// Returns the advertised disk capacity in 512-byte blocks.
    uint32_t block_count() const { return block_count_; }

private:
    static constexpr uint32_t SECTORS_PER_CLUSTER = 8;
    static constexpr uint32_t FAT_SECTORS = 32;
    static constexpr uint32_t ROOT_SECTORS = 16;
    static constexpr uint32_t FAT1_START = 1;
    static constexpr uint32_t FAT2_START = FAT1_START + FAT_SECTORS;
    static constexpr uint32_t ROOT_START = FAT2_START + FAT_SECTORS;
    static constexpr uint32_t DATA_START = ROOT_START + ROOT_SECTORS;
    static constexpr uint32_t README_CLUSTER = 2;

    /// Encodes FAT12 or FAT16 cluster links without exceeding the stored table.
    void set_fat_entry(uint16_t cluster, uint16_t value);
    /// Decodes cluster links for validating the host allocation chain.
    uint16_t fat_entry(uint16_t cluster) const;

    UsbRomSink sink_;
    // Keep the advertised FAT geometry; padding entries have no data clusters.
    static constexpr uint32_t FAT_STORAGE_SECTORS =
        ((MAX_STAGING_PAGES + 3u) * 2u + BLOCK_SIZE - 1u) / BLOCK_SIZE;
    uint8_t fat_[FAT_STORAGE_SECTORS * BLOCK_SIZE]{};
    uint8_t root_[ROOT_SECTORS * BLOCK_SIZE]{};
    uint8_t received_[MAX_STAGING_PAGES]{}; // Eight 512-byte sector-presence bits per page.
    uint16_t pages_[MAX_STAGING_PAGES]{};
    uint32_t capacity_ = MAX_CAPACITY;
    uint32_t staging_pages_ = MAX_STAGING_PAGES;
    uint32_t block_count_ = MAX_BLOCK_COUNT;
    bool fat12_ = false;
    bool sink_started_ = false;
    bool completion_sent_ = false;
    const char* fault_readme_ = nullptr;
    bool locked_ = false;
    /// Keeps boot-sector and root-directory labels identical.
    const char* label() const { return locked_ ? "FX3LOCKED  " : read_only() ? "FX3FAILED  " : "SUPERFX3   "; }
    uint32_t serial_ = 0x46583300u;
};
