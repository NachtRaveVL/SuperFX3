/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#include "snes_rom_installer.h"
#include "rom_write_policy.h"

#include <string.h>

namespace {
constexpr uint32_t INVALID_ADDRESS = 0xFFFFFFFFu;
constexpr uint16_t INVALID_PAGE = 0xFFFFu;
constexpr uint32_t PAGE_SIZE = ParallelRomProgrammer::MIN_SECTOR_SIZE;

bool page_marked(const uint8_t* bitmap, uint32_t address) {
    const uint32_t page = address / PAGE_SIZE;
    return (bitmap[page >> 3] & (1u << (page & 7u))) != 0;
}

void mark_sector(uint8_t* bitmap, const ParallelRomSector& sector) {
    for (uint32_t address = sector.base; address < sector.base + sector.size;
         address += PAGE_SIZE) {
        const uint32_t page = address / PAGE_SIZE;
        bitmap[page >> 3] |= static_cast<uint8_t>(1u << (page & 7u));
    }
}
}

SnesRomInstaller::SnesRomInstaller(const ParallelRomBus& bus,
                                   const SnesRomInstallHooks& hooks)
    : parallel_rom_(bus), bus_(bus), hooks_(hooks) {}

bool SnesRomInstaller::probe() {
    if (!parallel_rom_.probe()) {
        capacity_ = 0;
        status_ = SnesRomInstallStatus::UnsupportedFlash;
        return false;
    }
    capacity_ = parallel_rom_.capacity();
    if (status_ == SnesRomInstallStatus::UnsupportedFlash)
        status_ = SnesRomInstallStatus::Idle;
    return true;
}

bool SnesRomInstaller::active() const {
    // Explicit USB disconnect/cancel must stop an in-progress operation even
    // when the cartridge remains powered in standalone mode.
    return busy_ && hooks_.usb_mode && hooks_.usb_mode(hooks_.context);
}

void SnesRomInstaller::set_busy(bool busy) {
    if (busy_ == busy)
        return;
    busy_ = busy;
    if (hooks_.busy_irq)
        hooks_.busy_irq(hooks_.context, busy);
}

void SnesRomInstaller::fail(SnesRomInstallStatus status) {
    status_ = status;
    parallel_rom_.reset();
    staging_sector_ = INVALID_ADDRESS;
    staging_size_ = 0;
    staging_dirty_ = false;
    set_busy(false);
}

void SnesRomInstaller::abort() {
    if (busy_ || status_ == SnesRomInstallStatus::Ready)
        fail(SnesRomInstallStatus::Aborted);
}

bool SnesRomInstaller::begin(UsbRomFileType type) {
    if (!rom_writes_allowed() || !hooks_.usb_mode || !hooks_.usb_mode(hooks_.context)) {
        abort();
        return false;
    }
    if (busy_)
        return false;
    status_ = SnesRomInstallStatus::Receiving;
    type_ = type;
    file_size_ = 0;
    installed_info_ = {};
    upload_page_count_ = 0;
    staging_sector_ = INVALID_ADDRESS;
    staging_size_ = 0;
    staging_dirty_ = false;
    memset(spill_, 0xFF, sizeof(spill_));
    memset(erased_pages_, 0, sizeof(erased_pages_));
    memset(final_pages_, 0, sizeof(final_pages_));
    memset(copier_header_, 0xFF, sizeof(copier_header_));
    for (uint16_t& page : representative_)
        page = INVALID_PAGE;
    set_busy(true);
    // USB mode entry already probed the device. Direct callers may begin
    // without that step, but a known geometry is reused for the entire session.
    if (!capacity_ && !probe()) {
        fail(SnesRomInstallStatus::UnsupportedFlash);
        return false;
    }
    return true;
}

bool SnesRomInstaller::flush() {
    if (!active()) {
        abort();
        return false;
    }
    if (!staging_dirty_)
        return true;
    const ParallelRomSector sector{staging_sector_, staging_size_};
    if (!parallel_rom_.erase_sector(sector.base)) {
        fail(SnesRomInstallStatus::FlashError);
        return false;
    }
    for (uint32_t index = 0; index < sector.size; ++index) {
        if (!active()) {
            abort();
            return false;
        }
        if (sector_buffer_[index] != 0xFF &&
            !parallel_rom_.program_byte(sector.base + index, sector_buffer_[index])) {
            fail(SnesRomInstallStatus::FlashError);
            return false;
        }
        if (hooks_.service && (index & 0xFFu) == 0)
            hooks_.service(hooks_.context);
    }
    if (!active() || !parallel_rom_.verify(sector.base, sector_buffer_, sector.size) || !active()) {
        fail(active() ? SnesRomInstallStatus::FlashError : SnesRomInstallStatus::Aborted);
        return false;
    }
    mark_sector(erased_pages_, sector);
    staging_dirty_ = false;
    return true;
}

bool SnesRomInstaller::load_staging_sector(uint32_t address) {
    if (staging_sector_ != INVALID_ADDRESS && address >= staging_sector_ &&
        address - staging_sector_ < staging_size_)
        return true;
    ParallelRomSector sector{};
    if (!parallel_rom_.sector_at(address, sector) || !flush())
        return false;
    staging_sector_ = sector.base;
    staging_size_ = sector.size;
    if (page_marked(erased_pages_, sector.base)) {
        for (uint32_t i = 0; i < sector.size; ++i)
            sector_buffer_[i] = bus_.read(bus_.context, sector.base + i);
    } else {
        memset(sector_buffer_, 0xFF, sector.size);
    }
    return true;
}

bool SnesRomInstaller::stage(uint32_t file_offset, const uint8_t* data, size_t size) {
    if (!active()) {
        abort();
        return false;
    }
    if (status_ != SnesRomInstallStatus::Receiving)
        return false;
    return write_staged(file_offset, data, size);
}

bool SnesRomInstaller::write_staged(uint32_t file_offset, const uint8_t* data, size_t size) {
    const uint32_t limit = capacity_ + sizeof(spill_);
    if (!data || file_offset > limit || size > limit - file_offset) {
        fail(SnesRomInstallStatus::InvalidFile);
        return false;
    }
    for (size_t index = 0; index < size; ++index) {
        if (!active()) {
            fail(SnesRomInstallStatus::Aborted);
            return false;
        }
        const uint32_t address = file_offset + static_cast<uint32_t>(index);
        if (address >= capacity_) {
            spill_[address - capacity_] = data[index];
        } else {
            if (!load_staging_sector(address))
                return false;
            sector_buffer_[address - staging_sector_] = data[index];
            staging_dirty_ = true;
        }
    }
    return true;
}

uint8_t SnesRomInstaller::read(uint32_t file_offset) const {
    if (status_ == SnesRomInstallStatus::Receiving || status_ == SnesRomInstallStatus::Ready)
        return read_staged(file_offset);
    if (status_ != SnesRomInstallStatus::Complete || type_ == UsbRomFileType::Raw)
        return file_offset < capacity_ ?
            bus_.read(bus_.context, file_offset) : 0xFF;

    const bool fx3_dump = installed_info_.map == SnesRomMap::Fx3 &&
                          installed_info_.data_offset >= 4u * MIB;
    const uint32_t header_size = installed_info_.data_offset - (fx3_dump ? 4u * MIB : 0u);
    if (file_offset < header_size)
        return copier_header_[file_offset];
    const uint32_t source = fx3_dump && file_offset < installed_info_.data_offset ?
        (((file_offset - header_size) >> 16) << 15) | ((file_offset - header_size) & 0x7FFFu) :
        file_offset - installed_info_.data_offset;
    if (source >= installed_info_.size)
        return 0xFF;
    const uint32_t page = source / PAGE_SIZE;
    const uint16_t address = representative_[page];
    return address == INVALID_PAGE ? 0xFF :
        bus_.read(bus_.context, static_cast<uint32_t>(address) * PAGE_SIZE + source % PAGE_SIZE);
}

uint8_t SnesRomInstaller::read_staged(uint32_t offset) const {
    if (offset >= capacity_)
        return offset < capacity_ + sizeof(spill_) ?
            spill_[offset - capacity_] : 0xFF;
    if (staging_sector_ != INVALID_ADDRESS && offset >= staging_sector_ &&
        offset - staging_sector_ < staging_size_)
        return sector_buffer_[offset - staging_sector_];
    return page_marked(erased_pages_, offset) ?
        bus_.read(bus_.context, offset) : 0xFF;
}

void SnesRomInstaller::finish(uint32_t file_size) {
    if (status_ != SnesRomInstallStatus::Receiving)
        return;
    file_size_ = file_size;
    status_ = SnesRomInstallStatus::Ready;
}

bool SnesRomInstaller::finish(UsbRomFileType type, uint32_t file_size,
                              const uint16_t* pages, uint32_t page_count) {
    const uint32_t limit = type == UsbRomFileType::Raw ?
        capacity_ : capacity_ + sizeof(spill_);
    if (!active()) {
        abort();
        return false;
    }
    if (status_ != SnesRomInstallStatus::Receiving || !pages || !file_size ||
        file_size > limit || page_count > capacity_ / PAGE_SIZE + 4u ||
        page_count != (file_size + PAGE_SIZE - 1u) / PAGE_SIZE)
        return false;
    for (uint32_t i = 0; i < page_count; ++i) {
        if (pages[i] >= capacity_ / PAGE_SIZE + 4u)
            return false;
        for (uint32_t j = 0; j < i; ++j) {
            if (pages[i] == pages[j])
                return false;
        }
        upload_pages_[i] = pages[i];
    }
    upload_page_count_ = page_count;
    type_ = type;
    finish(file_size);
    return true;
}

bool SnesRomInstaller::materialize_upload() {
    // Put the finalized FAT chain into file order. Swap pages, updating every
    // displaced source reference, so fragmented or backwards chains cannot
    // overwrite unread source data. Contiguous uploads require no swaps.
    for (uint32_t destination = 0; destination < upload_page_count_; ++destination) {
        const uint32_t source = upload_pages_[destination];
        if (source == destination)
            continue;
        for (uint32_t i = 0; i < PAGE_SIZE; ++i) {
            swap_[0][i] = read_staged(destination * PAGE_SIZE + i);
            swap_[1][i] = read_staged(source * PAGE_SIZE + i);
        }
        if (!write_staged(destination * PAGE_SIZE, swap_[1], PAGE_SIZE) ||
            !write_staged(source * PAGE_SIZE, swap_[0], PAGE_SIZE))
            return false;
        for (uint32_t i = destination + 1u; i < upload_page_count_; ++i) {
            if (upload_pages_[i] == destination)
                upload_pages_[i] = static_cast<uint16_t>(source);
        }
    }
    if (!flush())
        return false;
    staging_sector_ = INVALID_ADDRESS;
    staging_size_ = 0;
    return true;
}

uint8_t SnesRomInstaller::read_source(void* context, uint32_t offset) {
    auto* installer = static_cast<SnesRomInstaller*>(context);
    return offset < installer->file_size_ ?
        installer->read_staged(offset) : 0xFF;
}

bool SnesRomInstaller::copy_to_temp(uint32_t source_offset, uint32_t size,
                                    uint32_t destination, bool descending) {
    if (!size)
        return true;
    if (destination > capacity_ || size > capacity_ - destination)
        return false;
    const uint32_t end = destination + size;
    uint32_t cursor = descending ? end : destination;
    while (descending ? cursor > destination : cursor < end) {
        ParallelRomSector sector{};
        if (!parallel_rom_.sector_at(descending ? cursor - 1u : cursor, sector))
            return false;
        memset(sector_buffer_, 0xFF, sector.size);

        const uint32_t copy_begin = sector.base > destination ? sector.base : destination;
        const uint32_t sector_end = sector.base + sector.size;
        const uint32_t copy_end = sector_end < end ? sector_end : end;
        for (uint32_t address = copy_begin; address < copy_end; ++address) {
            const uint32_t source = source_offset + address - destination;
            sector_buffer_[address - sector.base] = read_staged(source);
        }

        if (!active() || !parallel_rom_.erase_sector(sector.base))
            return false;
        for (uint32_t index = 0; index < sector.size; ++index) {
            if (!active())
                return false;
            if (sector_buffer_[index] != 0xFF &&
                !parallel_rom_.program_byte(sector.base + index, sector_buffer_[index]))
                return false;
            if (hooks_.service && (index & 0xFFu) == 0)
                hooks_.service(hooks_.context);
        }
        if (!parallel_rom_.verify(sector.base, sector_buffer_, sector.size))
            return false;
        mark_sector(erased_pages_, sector);
        cursor = descending ? sector.base : sector_end;
    }
    return true;
}

bool SnesRomInstaller::read_install_source(const SnesRomInfo& info, uint32_t offset,
                                           uint8_t& value) const {
    const uint32_t staged = info.data_offset + offset;
    if (staged >= capacity_) {
        value = read_staged(staged);
        return true;
    }

    if (!page_marked(final_pages_, staged)) {
        value = bus_.read(bus_.context, staged);
        return true;
    }

    const uint16_t representative = representative_[offset / PAGE_SIZE];
    if (representative == INVALID_PAGE)
        return false;
    value = bus_.read(bus_.context, static_cast<uint32_t>(representative) * PAGE_SIZE + offset % PAGE_SIZE);
    return true;
}

bool SnesRomInstaller::mapping_fits(const SnesRomInfo& info) {
    for (uint32_t physical = 0; physical < capacity_; physical += PAGE_SIZE) {
        bool assigned = false;
        for (uint32_t address = physical; address < ParallelRomProgrammer::MAX_CAPACITY;
             address += capacity_) {
            uint32_t source = 0;
            if (!snes_rom_source_offset(info, address, source))
                continue;
            if (!assigned) {
                for (uint32_t i = 0; i < PAGE_SIZE; ++i)
                    sector_buffer_[i] = read_staged(info.data_offset + source + i);
                assigned = true;
                continue;
            }
            for (uint32_t i = 0; i < PAGE_SIZE; ++i) {
                if (sector_buffer_[i] != read_staged(info.data_offset + source + i))
                    return false;
            }
        }
    }
    return true;
}

bool SnesRomInstaller::program_sector(const ParallelRomSector& sector, const SnesRomInfo& info) {
    const uint32_t address = sector.base;
    for (uint32_t index = 0; index < sector.size; ++index) {
        bool assigned = false;
        uint8_t value = 0xFF;
        for (uint32_t alias = address + index;
             alias < ParallelRomProgrammer::MAX_CAPACITY; alias += capacity_) {
            uint32_t source = 0;
            if (!snes_rom_source_offset(info, alias, source))
                continue;
            uint8_t candidate = 0;
            if (!read_install_source(info, source, candidate) ||
                (assigned && candidate != value))
                return false;
            value = candidate;
            assigned = true;
        }
        sector_buffer_[index] = value;
    }

    if (!active() || !parallel_rom_.erase_sector(address))
        return false;
    for (uint32_t index = 0; index < sector.size; ++index) {
        if (!active())
            return false;
        if (sector_buffer_[index] != 0xFF &&
            !parallel_rom_.program_byte(address + index, sector_buffer_[index]))
            return false;
        if (hooks_.service && (index & 0xFFu) == 0)
            hooks_.service(hooks_.context);
    }
    if (!parallel_rom_.verify(address, sector_buffer_, sector.size))
        return false;
    mark_sector(erased_pages_, sector);
    for (uint32_t page_address = address;
         page_address < address + sector.size;
         page_address += PAGE_SIZE) {
        for (uint32_t alias = page_address;
             alias < ParallelRomProgrammer::MAX_CAPACITY; alias += capacity_) {
            uint32_t source = 0;
            if (snes_rom_source_offset(info, alias, source))
                representative_[source / PAGE_SIZE] = static_cast<uint16_t>(page_address / PAGE_SIZE);
        }
    }
    mark_sector(final_pages_, sector);
    return true;
}

bool SnesRomInstaller::program_range(uint32_t begin, uint32_t end, bool descending,
                                     const SnesRomInfo& info) {
    if (begin > end || end > capacity_)
        return false;
    uint32_t cursor = descending ? end : begin;
    while (descending ? cursor > begin : cursor < end) {
        ParallelRomSector sector{};
        if (!parallel_rom_.sector_at(descending ? cursor - 1u : cursor, sector) ||
            sector.base < begin || sector.base + sector.size > end ||
            !program_sector(sector, info))
            return false;
        cursor = descending ? sector.base : sector.base + sector.size;
    }
    return true;
}

void SnesRomInstaller::build_representatives(const SnesRomInfo& info) {
    for (uint16_t& page : representative_)
        page = INVALID_PAGE;
    for (uint32_t address = 0; address < capacity_;
         address += PAGE_SIZE) {
        for (uint32_t alias = address;
             alias < ParallelRomProgrammer::MAX_CAPACITY; alias += capacity_) {
            uint32_t source = 0;
            if (snes_rom_source_offset(info, alias, source))
                representative_[source / PAGE_SIZE] = static_cast<uint16_t>(address / PAGE_SIZE);
        }
    }
}

bool SnesRomInstaller::mirror_rom(const SnesRomInfo& info, bool raw) {
    if (!hooks_.program_fx)
        return info.map != SnesRomMap::Fx3;
    const uint32_t limit = hooks_.fx_capacity ? hooks_.fx_capacity(hooks_.context) : 0u;
    if (!limit || limit % PAGE_SIZE)
        return false;
    for (uint32_t offset = 0; offset < limit; offset += PAGE_SIZE) {
        if (!active())
            return false;
        memset(sector_buffer_, 0xFF, PAGE_SIZE);
        uint32_t source = offset;
        // Preserve the existing GSU mirror and AOT identity within the first 3 MiB.
        if (!raw && info.map == SnesRomMap::Fx3 && offset < 3u * MIB) {
            if (!snes_rom_source_offset(info, 0x400000u + offset, source))
                return false;
        }
        const uint32_t length = raw ? file_size_ : info.size;
        for (uint32_t i = 0; i < PAGE_SIZE && source + i < length; ++i) {
            if (raw)
                sector_buffer_[i] = bus_.read(bus_.context, source + i);
            else if (!read_install_source(info, source + i, sector_buffer_[i]))
                return false;
        }
        if (!hooks_.program_fx(hooks_.context, offset, sector_buffer_, PAGE_SIZE))
            return false;
        if (hooks_.service)
            hooks_.service(hooks_.context);
    }
    return true;
}

bool SnesRomInstaller::install(const SnesRomInfo& info) {
    if (info.map == SnesRomMap::Fx3 && !hooks_.program_fx)
        return false;
    if (info.data_offset) {
        for (uint32_t index = 0; index < sizeof(copier_header_); ++index)
            copier_header_[index] = bus_.read(bus_.context, index);
    }

    if (!mapping_fits(info))
        return false;

    SnesRomInfo source_info = info;
    const uint32_t header_size = info.data_offset >= 4u * MIB ?
        info.data_offset - 4u * MIB : info.data_offset;
    if (header_size == 512u) {
        if (!copy_to_temp(info.data_offset, info.size, info.data_offset - header_size, false))
            return false;
        source_info.data_offset -= header_size;
    }

    const uint32_t half = capacity_ / 2u;
    if (source_info.map == SnesRomMap::LoRom) {
        if (!program_range(0, capacity_, true, source_info))
            return false;
    } else if (source_info.map == SnesRomMap::HiRom && capacity_ > 4u * MIB) {
        if (!program_range(4u * MIB, 8u * MIB, false, source_info) ||
            (capacity_ > 8u * MIB &&
             !program_range(12u * MIB, capacity_, false, source_info)) ||
            !program_range(0, 4u * MIB, false, source_info) ||
            (capacity_ > 8u * MIB &&
             !program_range(8u * MIB, 12u * MIB, false, source_info)))
            return false;
    } else if (source_info.map == SnesRomMap::ExLoRom ||
               source_info.map == SnesRomMap::ExHiRom) {
        if (!program_range(half, capacity_, false, source_info) ||
            !program_range(0, half, false, source_info))
            return false;
    } else if (source_info.map == SnesRomMap::Fx3) {
        const bool source_upper = source_info.data_offset >= half;
        if (!program_range(source_upper ? 0 : half, source_upper ? half : capacity_,
                           false, source_info) ||
            !program_range(source_upper ? half : 0, source_upper ? capacity_ : half,
                           false, source_info))
            return false;
    } else if (!program_range(0, capacity_, false, source_info)) {
        return false;
    }
    build_representatives(source_info);
    // A failed or hardware-protected NOR must never advance to QSPI programming.
    if (!mirror_rom(source_info, false))
        return false;
    // Commit the descriptor only after both destinations have verified.
    // $7E is SNES WRAM, so this sector was emitted erased and has no ROM source.
    if (capacity_ == ParallelRomProgrammer::MAX_CAPACITY) {
        uint8_t descriptor[SNES_ROM_DESCRIPTOR_SIZE];
        snes_rom_descriptor(info, descriptor);
        for (uint32_t step = 0; step < sizeof(descriptor); ++step) {
            const uint32_t index = (step + 4u) % sizeof(descriptor); // Magic last.
            if (!active() || !parallel_rom_.program_byte(SNES_ROM_DESCRIPTOR_ADDRESS + index,
                                                         descriptor[index]))
                return false;
        }
        if (!parallel_rom_.verify(SNES_ROM_DESCRIPTOR_ADDRESS, descriptor, sizeof(descriptor)))
            return false;
    }
    return true;
}

bool SnesRomInstaller::verify_raw() const {
    if (file_size_ != capacity_)
        return false;
    for (uint32_t address = 0; address < file_size_; ++address) {
        (void)bus_.read(bus_.context, address);
        if (hooks_.service && (address & 0xFFu) == 0)
            hooks_.service(hooks_.context);
        if (!active())
            return false;
    }
    return true;
}

bool SnesRomInstaller::process() {
    if (status_ != SnesRomInstallStatus::Ready)
        return false;
    if (!active()) {
        fail(SnesRomInstallStatus::Aborted);
        return false;
    }
    status_ = SnesRomInstallStatus::Programming;

    if (!materialize_upload()) {
        if (status_ == SnesRomInstallStatus::Programming)
            fail(active() ? SnesRomInstallStatus::FlashError : SnesRomInstallStatus::Aborted);
        return false;
    }

    if (type_ == UsbRomFileType::Raw) {
        if (!verify_raw()) {
            fail(active() ? SnesRomInstallStatus::InvalidFile : SnesRomInstallStatus::Aborted);
            return false;
        }
        if (!mirror_rom({}, true)) {
            fail(active() ? SnesRomInstallStatus::FlashError : SnesRomInstallStatus::Aborted);
            return false;
        }
    } else {
        SnesRomInfo info{};
        if (!snes_rom_detect({this, read_source}, file_size_,
                             type_ == UsbRomFileType::Smc, info)) {
            fail(SnesRomInstallStatus::InvalidFile);
            return false;
        }
        if (!install(info)) {
            fail(active() ? SnesRomInstallStatus::FlashError :
                            SnesRomInstallStatus::Aborted);
            return false;
        }
        installed_info_ = info;
    }

    status_ = SnesRomInstallStatus::Complete;
    set_busy(false);
    return true;
}
