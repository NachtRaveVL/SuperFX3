#include <array>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "../usb/usb_rom_loader.h"
#include "../platform/rp2350/snes_bus.h"
#include "test_hardware.h"
#include "../storage/parallel_rom_programmer.h"
#include "../storage/snes_rom_layout.h"
#include "test_support.h"

namespace {
bool present = false;
bool started = true;
uint32_t bus_acquisitions = 0;
bool valid = false;
bool query = false;
bool native = false;
bool status_selected = false;
unsigned pattern_writes = 0;
bool autoselect = false;
unsigned unlock_step = 0;
uint32_t probes = 0;
std::vector<std::pair<uint32_t, uint8_t>> writes;

uint8_t read(void*, uint32_t address) {
    if (status_selected)
        return 0x80;
    if (autoselect) {
        switch (address) {
        case 0x00: return 0x01;
        case 0x02: return 0x7E;
        case 0x1C: return 0x10;
        case 0x1E: return 0x00;
        default: return 0xFF;
        }
    }
    if (!valid || !query)
        return 0xFF;
    // S29GL064S-04: bottom eight 8 KiB sectors followed by 127 64 KiB sectors.
    switch (address) {
    case 0x20: return 'Q';
    case 0x22: return 'R';
    case 0x24: return 'Y';
    case 0x26: return 2;
    case 0x4E: return 23;
    case 0x58: return 2;
    case 0x5A: return 7;
    case 0x5E: return 0x20;
    case 0x62: return 126;
    case 0x68: return 1;
    case 0x2A: return 0x40;
    case 0x80: return 'P';
    case 0x82: return 'R';
    case 0x84: return 'I';
    case 0x8A: return native ? 0x20 : 0x10;
    case 0x9E: return 2;
    default: return 0;
    }
}
void write(void*, uint32_t address, uint8_t data) {
    writes.emplace_back(address, data);
    if (address == 0xAAu && data == 0x98u) {
        ++probes;
        query = true;
    } else if (address == 0 && data == 0xF0) {
        query = false;
        autoselect = false;
        status_selected = false;
        unlock_step = 0;
    } else if (unlock_step == 0 && address == 0xAAA && data == 0xAA) {
        unlock_step = 1;
    } else if (unlock_step == 1 && address == 0x555 && data == 0x55) {
        unlock_step = 2;
    } else if (unlock_step == 2 && address == 0xAAA && data == 0x90) {
        autoselect = true;
        unlock_step = 0;
    } else if (native && address == 0xAAA && (data == 0x70 || data == 0x71)) {
        status_selected = data == 0x70;
    } else if (native && ((address == 0x5554AB && data == 0xFF) ||
                          (address == 0x2AAB54 && data == 0x00))) {
        ++pattern_writes;
        status_selected = false;
    } else {
        test_require(false, "probe attempted destructive NOR operation");
    }
}
uint64_t time(void*) { return 0; }
ParallelRomContinuity check_continuity(void*) {
    test_require(query, "continuity check outside CFI mode");
    ParallelRomContinuity c{};
    c.checked = true;
    c.idle_up = 0xFF;
    for (unsigned i = 0; i < 3; ++i) {
        c.selected_down[i] = valid ? static_cast<uint8_t>("QRY"[i]) : 0xF7;
        c.selected_up[i] = valid ? static_cast<uint8_t>("QRY"[i]) : 0xFF;
    }
    return c;
}
}

ParallelRomBus parallel_rom_gpio_bus() {
    ++bus_acquisitions;
    return {nullptr, read, write, time, nullptr, nullptr, check_continuity};
}
bool snes_bus_usb_mode() { return started && !present; }
void snes_bus_poll_presence() {}
void snes_bus_set_console_allowed(bool) {}
bool snes_bus_fault_usb_mode() { return !started && !present; }
SnesNorResetTiming snes_bus_nor_reset_timing() {
    return {5000, 6000, 6001, 7001, 1000, 1000};
}
void snes_busy_irq_write(void*, bool asserted) {
    test_require(!asserted, "fault mode asserted programming IRQ");
}
bool qspi_rom_program(void*, uint32_t, const uint8_t*, uint32_t) {
    test_require(false, "fault mode wrote QSPI");
    return false;
}
uint32_t qspi_rom_capacity(void*) { return 3u * 1024u * 1024u; }
void snes_pio_set_rom_map(SnesRomMap, uint32_t) {}
void qspi_save_set_enabled(bool) {}

extern "C" void tud_umount_cb();
extern "C" bool tud_msc_test_unit_ready_cb(uint8_t);
extern "C" bool tud_msc_is_writable_cb(uint8_t);
extern "C" bool tud_msc_start_stop_cb(uint8_t, uint8_t, bool, bool);
extern "C" int32_t tud_msc_read10_cb(uint8_t, uint32_t, uint32_t, void*, uint32_t);
extern "C" int32_t tud_msc_write10_cb(uint8_t, uint32_t, uint32_t, uint8_t*, uint32_t);

static void test_startup_fault() {
    started = false;
    present = true;
    tud_umount_cb(); // A disconnect before initialization must not touch NOR.
    usb_rom_loader_set_startup_fault("Core 1", "Startup acknowledgement timed out");
    test_require(usb_rom_loader_init(), "fault USB initialization failed");
    usb_rom_loader_set_enabled(true);
    test_require(!tud_msc_test_unit_ready_cb(0), "fault media mounted in a powered console");
    present = false;
    for (unsigned i = 0; i < 50; ++i) {
        usb_rom_loader_set_enabled(true);
        usb_rom_loader_task();
    }
    test_require(tud_msc_test_unit_ready_cb(0) && !tud_msc_is_writable_cb(0),
                 "startup failure did not mount read-only media before SNES bus startup");
    std::array<uint8_t, 512> block{};
    test_require(tud_msc_read10_cb(0, 0, 0, block.data(), block.size()) == 512 &&
                 std::memcmp(block.data() + 43, "FX3FAILED  ", 11) == 0,
                 "startup failure volume label missing");
    test_require(tud_msc_read10_cb(0, 65, 0, block.data(), block.size()) == 512 &&
                 std::memcmp(block.data(), "FX3FAILED  ", 11) == 0,
                 "startup failure root label missing");
    std::array<char, 1025> report{};
    test_require(tud_msc_read10_cb(0, 81, 0, report.data(), 1024) == 1024 &&
                 std::strstr(report.data(), "Stage: Core 1") &&
                 std::strstr(report.data(), "Startup acknowledgement timed out") &&
                 std::strstr(report.data(), "No erase/program attempted."),
                 "startup fault report omitted stage, reason or safety information");
    test_require(tud_msc_write10_cb(0, 89, 0, block.data(), block.size()) < 0,
                 "startup failure exposed writable media");
    test_require(tud_msc_start_stop_cb(0, 0, false, true), "startup fault eject failed");
    tud_umount_cb();
    present = true;
    usb_rom_loader_set_enabled(false);
    present = false;
    usb_rom_loader_set_enabled(true);
    usb_rom_loader_set_startup_fault("Other", "Must not overwrite first failure");
    test_require(tud_msc_test_unit_ready_cb(0) && !tud_msc_is_writable_cb(0) &&
                 tud_msc_read10_cb(0, 81, 0, report.data(), 1024) == 1024 &&
                 std::strstr(report.data(), "Stage: Core 1"),
                 "startup fault did not remain latched across eject/presence changes");
    test_require(bus_acquisitions == 0 && probes == 0 && writes.empty(),
                 "startup diagnostic touched NOR or constructed the installer");
    std::puts("usb_startup_fault_tests: PASS");
}

static void test_native_fault() {
    valid = native = true;
    usb_rom_loader_init();
    usb_rom_loader_set_enabled(true);
    for (unsigned i = 0; i < 100; ++i) {
        usb_rom_loader_set_enabled(true);
        usb_rom_loader_task();
    }
    test_require(probes == 1 && pattern_writes == 2 &&
                 tud_msc_test_unit_ready_cb(0) && !tud_msc_is_writable_cb(0),
                 "native continuity failure did not latch fault media");
    std::array<char, 1025> report{};
    test_require(tud_msc_read10_cb(0, 81, 0, report.data(), 1024) == 1024 &&
                 std::strstr(report.data(), "Bus continuity: PASS") &&
                 std::strstr(report.data(), "Native continuity: FAIL; status before/after (hex bytes): 80/80") &&
                 std::strstr(report.data(), "sector size: 65536 bytes") &&
                 std::strstr(report.data(), "No erase/program attempted. Power-cycle to retry."),
                 "native fault report incomplete");
    std::puts("usb_native_continuity_tests: PASS");
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "native") == 0) {
        test_native_fault();
        return 0;
    }
    if (argc > 1) {
        test_startup_fault();
        return 0;
    }
    sdk_test::busy_wait_cycles = 7200u * 150u;
    usb_rom_loader_init();
    usb_rom_loader_set_enabled(true);
    for (unsigned i = 0; i < 100; ++i) {
        usb_rom_loader_set_enabled(true);
        usb_rom_loader_task();
    }
    test_require(probes == 1 && writes.size() == 7,
                 "failed CFI detection retried instead of latching USB fault mode");
    test_require(tud_msc_test_unit_ready_cb(0) && !tud_msc_is_writable_cb(0),
                 "NOR failure did not expose ready, read-only diagnostic media");
    std::array<uint8_t, 512> block{};
    test_require(tud_msc_read10_cb(0, 0, 0, block.data(), block.size()) == 512 &&
                 std::memcmp(block.data() + 43, "FX3FAILED  ", 11) == 0,
                 "diagnostic FAT volume label missing");
    const std::array<uint8_t, 4> fault_serial{block[39], block[40], block[41], block[42]};
    std::array<char, 1025> report{};
    test_require(tud_msc_read10_cb(0, 81, 0, report.data(), 1024) == 1024 &&
                 std::strstr(report.data(), "FF FF FF") &&
                 std::strstr(report.data(), "No valid CFI QRY signature") &&
                 std::strstr(report.data(), "JEDEC ID (hex bytes): 01 7E 10 00") &&
                 std::strstr(report.data(), "bus init 5000 us; CFI probe 7200 us") &&
                 std::strstr(report.data(), "NOR reset: pulse 1 us; guard 1000 us; wait 1000 us") &&
                 std::strstr(report.data(), "Bus continuity: FAIL") &&
                 std::strstr(report.data(), "DQ bias mismatch (8-bit hex mask): 08") &&
                 std::strstr(report.data(), "Native continuity: not run") &&
                 std::strstr(report.data(), "No erase/program attempted."),
                 "fault README omitted actual CFI bytes, reason, or timing");
    for (uint32_t lba : {0u, 1u, 65u, 89u})
        test_require(tud_msc_write10_cb(0, lba, 0, block.data(), block.size()) < 0,
                     "diagnostic filesystem accepted a write");
    test_require(tud_msc_start_stop_cb(0, 0, false, true) &&
                 !tud_msc_test_unit_ready_cb(0) && writes.size() == 7,
                 "read-only eject attempted programming");

    present = true;
    usb_rom_loader_set_enabled(false);
    test_require(!tud_msc_test_unit_ready_cb(0), "media remained ready with SNES present");
    present = false;
    valid = true;
    usb_rom_loader_set_enabled(true);
    test_require(probes == 2 && tud_msc_is_writable_cb(0) &&
                 tud_msc_read10_cb(0, 0, 0, block.data(), block.size()) == 512 &&
                 std::memcmp(block.data() + 43, "SUPERFX3   ", 11) == 0 &&
                 std::memcmp(block.data() + 39, fault_serial.data(), 4) != 0,
                 "fresh standalone session did not recover from fault using mixed geometry");
    std::puts("usb_nor_fault_tests: PASS");
}
