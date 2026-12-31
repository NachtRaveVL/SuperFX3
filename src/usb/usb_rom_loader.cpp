/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#include "usb_rom_loader.h"
#include "version.h"

#include "platform/rp2350/parallel_rom_gpio.h"
#include "platform/rp2350/fx_backend.h"
#include "platform/rp2350/qspi_rom.h"
#include "platform/rp2350/qspi_save.h"
#include "platform/rp2350/snes_bus.h"
#include "platform/rp2350/snes_pio.h"
#include "storage/snes_rom_installer.h"
#include "storage/fx3_qspi_layout.h"
#include "storage/rom_write_policy.h"
#include "storage/usb_rom_volume.h"

#include "tusb.h"
#include "pico/time.h"
#include "pico/unique_id.h"

#include <string.h>

namespace {
// SYNCHRONIZE CACHE (10) is not named in the bundled TinyUSB SCSI enum.
constexpr uint8_t SCSI_SYNCHRONIZE_CACHE_10 = 0x35;
bool g_init_attempted = false;
bool g_initialized = false;
bool g_fatal_fault = false;
bool g_enabled = false;
bool g_in_msc_callback = false;
char g_fault_readme[1024]{};

/// Bounded diagnostic formatter suitable for an embedded stack.
struct FaultReport {
    size_t used = 0;
    void append(const char* text) {
        while (*text && used + 1u < sizeof(g_fault_readme))
            g_fault_readme[used++] = *text++;
    }
    void hex(uint32_t value, unsigned digits) {
        constexpr char HEX[] = "0123456789ABCDEF";
        while (digits && used + 1u < sizeof(g_fault_readme)) {
            --digits;
            g_fault_readme[used++] = HEX[(value >> (digits * 4u)) & 0x0Fu];
        }
    }
    void decimal(uint64_t value) {
        char buf[21];
        char* digit = buf + sizeof(buf) - 1u;
        *digit = '\0';
        do {
            *--digit = static_cast<char>('0' + value % 10u);
            value /= 10u;
        } while (value);
        append(digit);
    }
    void finish() { g_fault_readme[used] = '\0'; }
};

void format_probe_fault(const ParallelRomProbeInfo& info, uint64_t probe_us) {
    FaultReport report;
    const auto bytes = [&report](const uint8_t* data, unsigned count) {
        for (unsigned i = 0; i < count; ++i) {
            if (i) report.append(" ");
            report.hex(data[i], 2);
        }
    };
    report.append("SuperFX3 NOR fault - programming disabled\r\nReason: ");
    report.append(parallel_rom_probe_message(info.status));
    report.append("\r\nCFI signature (hex bytes): ");
    bytes(info.signature, 3);
    report.append(" (expected 51 52 59 hex bytes)\r\n");
    if (info.jedec_attempted) {
        const auto& id = info.jedec_id;
        const uint8_t data[]{id.manufacturer, id.device_code_1, id.device_code_2, id.device_code_3};
        report.append("JEDEC ID (hex bytes): ");
        bytes(data, 4); report.append("\r\n");
    }
    if (info.continuity.checked) {
        const auto& c = info.continuity;
        const bool valid = info.signature[0] == 'Q' && info.signature[1] == 'R' && info.signature[2] == 'Y';
        report.append("Bus continuity: ");
        report.append(c.failed(valid) ? "FAIL" : valid ? "PASS" : "INCONCLUSIVE");
        report.append("\r\nDQ idle down/up (hex bytes): ");
        report.hex(c.idle_down, 2); report.append("/"); report.hex(c.idle_up, 2);
        report.append("\r\nDQ selected CFI down/up (hex bytes): ");
        bytes(c.selected_down, 3); report.append(" / "); bytes(c.selected_up, 3);
        report.append("\r\nDQ bias mismatch (8-bit hex mask): ");
        report.hex(c.dq_mismatch(), 2);
        report.append("\r\nRP2350 pad mismatches (hex masks): A (24-bit) ");
        report.hex(c.address_mismatch, 6);
        report.append("; DQ (8-bit) "); report.hex(c.write_data_mismatch, 2);
        report.append("; CTRL (7-bit) "); report.hex(c.control_mismatch, 2);
        report.append("; reset "); report.append(c.reset_low ? "LOW" : "HIGH");
        report.append("\r\n");
        if (c.control_mismatch) {
            const char* signals[]{"/RD", "/WR", "/ROM_CE", "/A_OE", "/C_OE", "D_DIR", "/D_OE"};
            report.append("Control suspects:");
            for (unsigned i = 0; i < 7; ++i)
                if (c.control_mismatch & (1u << i)) {
                    report.append(" "); report.append(signals[i]);
                }
            report.append("\r\n");
        }
    }
    report.append("Native continuity: ");
    switch (info.die_continuity) {
    case NorDieContinuity::NotIdentified: report.append("not run (device not identified)"); break;
    case NorDieContinuity::Unsupported: report.append("not supported/verified"); break;
    case NorDieContinuity::StatusFailed:
        report.append("FAIL; status before (hex byte): ");
        report.hex(info.status_before, 2); report.append(" (expected 80 hex byte)"); break;
    case NorDieContinuity::Passed:
    case NorDieContinuity::PatternFailed:
        report.append(info.die_continuity == NorDieContinuity::Passed ? "PASS" : "FAIL");
        report.append("; status before/after (hex bytes): ");
        report.hex(info.status_before, 2); report.append("/"); report.hex(info.status_after, 2);
        report.append(" (expected 80/81 hex bytes)"); break;
    }
    report.append("\r\n");
    if (info.header_read) {
        report.append("CFI command set (hex ID): "); report.hex(info.command_set, 4);
        report.append("; size exponent (log2 bytes): "); report.decimal(info.capacity_power);
        report.append("; erase regions: "); report.decimal(info.region_count); report.append(" regions\r\n");
    }
    if (info.region_read) {
        report.append("Last erase region (zero-based index): "); report.decimal(info.region);
        report.append("; sector size: "); report.decimal(info.sector_size); report.append(" bytes");
        report.append("; sector count: "); report.decimal(info.sector_count); report.append(" sectors\r\n");
    }
    const SnesNorResetTiming timing = snes_bus_nor_reset_timing();
    report.append("RP2350 uptime: bus init "); report.decimal(timing.bus_init_us); report.append(" us");
    report.append("; CFI probe "); report.decimal(probe_us); report.append(" us\r\n");
    report.append("NOR reset: pulse "); report.decimal(timing.released_us - timing.asserted_us);
    report.append(" us; guard "); report.decimal(timing.guard_us);
    report.append(" us; wait "); report.decimal(timing.wait_us); report.append(" us\r\n");
    report.append("Inspect NOR/RP2350 solder joints and bus connections.\r\n"
                  "No erase/program attempted. Power-cycle to retry.\r\n");
    report.finish();
}

// Fault media never grants flash ownership.
bool media_mode() {
    return g_fatal_fault ? snes_bus_fault_usb_mode() : snes_bus_usb_mode();
}

bool usb_mode(void*) {
    snes_bus_poll_presence();
    return g_enabled && snes_bus_usb_mode();
}
void busy_irq(void*, bool asserted) { snes_busy_irq_write(nullptr, asserted); }
void service_usb(void*) {
    if (g_initialized && g_enabled && !g_in_msc_callback)
        tud_task();
}

SnesRomInstaller& installer() {
    static ParallelRomBus bus = parallel_rom_gpio_bus();
    static SnesRomInstaller value(bus, {nullptr, usb_mode, busy_irq, service_usb, qspi_rom_program, qspi_rom_capacity});
    return value;
}

bool sink_begin(void*, UsbRomFileType type, uint32_t) {
#if SUPERFX3_AOT
    fx3_aot_rom_changed();
#endif
    if (!installer().begin(type))
        return false;
    snes_bus_set_console_allowed(false);
    return true;
}
bool sink_write(void*, uint32_t offset, const uint8_t* data, size_t size) {
    return installer().stage(offset, data, size);
}
uint8_t sink_read(void*, uint32_t offset) { return installer().read(offset); }
bool sink_complete(void*, UsbRomFileType type, uint32_t size,
                   const uint16_t* pages, uint32_t count) {
    return installer().finish(type, size, pages, count);
}
bool sink_flush(void*) { return installer().flush(); }

UsbRomVolume& volume() {
    static UsbRomVolume value({nullptr, sink_begin, sink_write, sink_read, sink_complete, sink_flush});
    return value;
}
}

bool usb_rom_loader_init() {
    if (g_init_attempted)
        return g_initialized;
    g_init_attempted = true;
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1]{};
    pico_get_unique_board_id_string(board_id, sizeof(board_id));
    uint32_t seed = static_cast<uint32_t>(time_us_64());
    for (const char* ch = board_id; *ch; ++ch)
        seed = (seed ^ static_cast<uint8_t>(*ch)) * 16777619u;
    volume().seed_serial(seed);
    volume().reset();
    g_initialized = tusb_init();
    if (g_initialized)
        tud_disconnect();
    return g_initialized;
}

static void set_fatal_fault(const char* stage, const char* reason, bool startup) {
    // Latch the first fatal fault until reset.
    if (g_fatal_fault)
        return;
    usb_rom_loader_set_enabled(false);
    g_fatal_fault = true;
    FaultReport report;
    report.append(startup ? "SuperFX3 startup failure - programming disabled\r\nStage: " :
                            "SuperFX3 runtime failure - programming disabled\r\nStage: ");
    report.append(stage ? stage : "Unknown");
    report.append("\r\nReason: ");
    report.append(reason ? reason : "Unknown startup error");
    report.append("\r\nRP2350 uptime: ");
    report.decimal(time_us_64()); report.append(" us");
    report.append(startup ? "\r\nNo erase/program attempted." : "\r\nProgramming disabled.");
    report.append("\r\nReset or power-cycle the cartridge to retry.\r\n");
    report.finish();
    volume().set_fault(g_fault_readme);
}

void usb_rom_loader_set_startup_fault(const char* stage, const char* reason) {
    set_fatal_fault(stage, reason, true);
}

void usb_rom_loader_set_runtime_fault(const char* stage, const char* reason) {
    set_fatal_fault(stage, reason, false);
}

void usb_rom_loader_set_enabled(bool enabled) {
    enabled = enabled && media_mode();
    if (!g_initialized || enabled == g_enabled)
        return;
    g_enabled = enabled;
    if (enabled) {
        if (g_fatal_fault) {
            // Restore diagnostic media without probing NOR.
            volume().reset();
        } else {
            // Exactly one bounded NOR probe per entry to standalone mode.
            const uint64_t probe_us = time_us_64();
            if (!rom_writes_allowed()) {
                volume().set_fault("SuperFX3 ROM write protection enabled.\r\n"
                                   "NOR and QSPI ROM uploads disabled.\r\n"
                                   "Saves and BOOTSEL firmware updates remain available.\r\n", true);
            } else if (installer().probe()) {
                if (installer().capacity() != fx3_qspi::layout().nor_size)
                    volume().set_fault("SuperFX3 NOR capacity changed since startup.\r\n"
                                       "Power-cycle to recalculate QSPI partitions.\r\n");
                else
                    volume().set_capacity(installer().capacity());
            } else {
                format_probe_fault(installer().probe_info(), probe_us);
                volume().set_fault(g_fault_readme);
            }
        }
        if (media_mode())
            tud_connect();
        else
            g_enabled = false;
    } else {
        if (!volume().read_only())
            installer().abort();
        tud_disconnect();
    }
}

void usb_rom_loader_task() {
    if (!g_initialized || !g_enabled)
        return;
    tud_task();
    if (!volume().read_only() && installer().status() == SnesRomInstallStatus::Ready &&
        installer().process()) {
        const SnesRomInfo installed = installer().installed_info();
        snes_pio_set_rom_map(installed.map, installed.ram_size);
        qspi_save_set_enabled(snes_rom_has_persistent_ram(installed));
        snes_bus_set_console_allowed(true);
    }
}

extern "C" void tud_msc_inquiry_cb(uint8_t, uint8_t vendor_id[8],
                                    uint8_t product_id[16], uint8_t product_rev[4]) {
    memcpy(vendor_id, "NR-RETRO", 8);
    memcpy(product_id, "SUPERFX3 LOADER ", 16);
    memcpy(product_rev, fx3_version::MSC_REVISION, 4);
}

extern "C" bool tud_msc_test_unit_ready_cb(uint8_t lun) {
    const bool ready = g_enabled && media_mode() && !volume().ejected();
    if (!ready)
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
    return ready;
}

extern "C" void tud_msc_capacity_cb(uint8_t, uint32_t* block_count,
                                     uint16_t* block_size) {
    *block_count = volume().block_count();
    *block_size = UsbRomVolume::BLOCK_SIZE;
}

extern "C" bool tud_msc_start_stop_cb(uint8_t, uint8_t, bool start, bool load_eject) {
    if (!g_enabled || !media_mode())
        return false;
    if (!start && load_eject) {
        g_in_msc_callback = true;
        const bool ok = volume().eject();
        g_in_msc_callback = false;
        return ok;
    }
    return !volume().ejected();
}

extern "C" bool tud_msc_is_writable_cb(uint8_t) {
    return g_enabled && media_mode() && !volume().ejected() &&
        !volume().read_only();
}

extern "C" void tud_umount_cb() {
    // TinyUSB can report disconnect before a normal NOR session has begun.
    if (g_enabled && !volume().read_only())
        installer().abort();
}

extern "C" int32_t tud_msc_read10_cb(uint8_t, uint32_t lba, uint32_t offset,
                                      void* buffer, uint32_t size) {
    if (!g_enabled || !media_mode() || volume().ejected() ||
        offset != 0 || size % UsbRomVolume::BLOCK_SIZE != 0)
        return -1;
    auto* output = static_cast<uint8_t*>(buffer);
    for (uint32_t done = 0; done < size; done += UsbRomVolume::BLOCK_SIZE) {
        if (!volume().read(lba + done / UsbRomVolume::BLOCK_SIZE, output + done,
                           UsbRomVolume::BLOCK_SIZE))
            return -1;
    }
    return static_cast<int32_t>(size);
}

extern "C" int32_t tud_msc_write10_cb(uint8_t, uint32_t lba, uint32_t offset,
                                       uint8_t* buffer, uint32_t size) {
    if (!g_enabled || volume().ejected() || volume().read_only() || offset != 0 ||
        size % UsbRomVolume::BLOCK_SIZE != 0 || !snes_bus_usb_mode())
        return -1;
    g_in_msc_callback = true;
    bool ok = true;
    for (uint32_t done = 0; done < size; done += UsbRomVolume::BLOCK_SIZE) {
        if (!volume().write(lba + done / UsbRomVolume::BLOCK_SIZE, buffer + done,
                            UsbRomVolume::BLOCK_SIZE)) {
            ok = false;
            break;
        }
    }
    g_in_msc_callback = false;
    return ok ? static_cast<int32_t>(size) : -1;
}

extern "C" int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16],
                                    void*, uint16_t) {
    switch (scsi_cmd[0]) {
    case SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL:
        return 0;
    case SCSI_SYNCHRONIZE_CACHE_10:
        // A cache flush is not a file close. Hosts also flush growing files.
        g_in_msc_callback = true;
        {
            const bool ok = g_enabled && media_mode() && volume().flush();
            g_in_msc_callback = false;
            return ok ? 0 : -1;
        }
    default:
        tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
        return -1;
    }
}
