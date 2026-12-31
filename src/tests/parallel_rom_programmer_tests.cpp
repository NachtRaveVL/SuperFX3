#include <cstdint>
#include <cstdio>
#include <deque>
#include <utility>
#include <vector>

#include "../storage/parallel_rom_programmer.h"
#include "test_support.h"

struct FakeRom {
    std::vector<std::pair<uint32_t, uint8_t>> writes;
    std::deque<uint8_t> reads;
    uint64_t now = 0;
    unsigned service_count = 0;
    std::vector<uint32_t> delays;
};

static uint8_t fake_read(void* context, uint32_t) {
    auto& rom = *static_cast<FakeRom*>(context);
    ++rom.now;
    if (rom.reads.empty())
        return 0xFF;
    const uint8_t value = rom.reads.front();
    rom.reads.pop_front();
    return value;
}

static void fake_write(void* context, uint32_t address, uint8_t data) {
    static_cast<FakeRom*>(context)->writes.emplace_back(address, data);
}

static uint64_t fake_time(void* context) {
    return static_cast<FakeRom*>(context)->now++;
}

static void fake_service(void* context) {
    ++static_cast<FakeRom*>(context)->service_count;
}

static void fake_delay(void* context, uint32_t us) {
    auto& rom = *static_cast<FakeRom*>(context);
    rom.delays.push_back(us);
    rom.now += us;
}

static ParallelRomProgrammer programmer(FakeRom& rom) {
    return ParallelRomProgrammer({&rom, fake_read, fake_write, fake_time, fake_service, fake_delay});
}

static void probe(ParallelRomProgrammer& flash, FakeRom& rom, uint8_t size_power) {
    const uint16_t sectors = static_cast<uint16_t>((1u << size_power) /
        ParallelRomProgrammer::MAX_SECTOR_SIZE);
    rom.reads = {'Q', 'R', 'Y', 2, 0, size_power, 1,
                 static_cast<uint8_t>(sectors - 1u),
                 static_cast<uint8_t>((sectors - 1u) >> 8), 0, 2};
    test_require(flash.probe(), "valid uniform CFI geometry was rejected");
    test_require(flash.capacity() == (1u << size_power), "CFI capacity was decoded incorrectly");
    rom.writes.clear();
}

static void require_writes(const FakeRom& rom,
                           std::initializer_list<std::pair<uint32_t, uint8_t>> expected,
                           const char* message) {
    test_require(rom.writes == std::vector<std::pair<uint32_t, uint8_t>>(expected), message);
}

static void test_byte_program_sequence() {
    FakeRom rom;
    auto flash = programmer(rom);
    probe(flash, rom, 24);
    rom.reads = {0x05, 0xA5, 0xA5};
    test_require(flash.program_byte(0x123456, 0xA5),
                 "byte program rejected successful DQ7 completion");
    require_writes(rom, {
        {0xAAA, 0xAA}, {0x555, 0x55}, {0xAAA, 0xA0}, {0x123456, 0xA5},
    }, "byte program did not use the IS29GL byte-mode AAA/555 unlock sequence");
    test_require(rom.service_count == 1,
                 "byte program did not service USB while data polling");
}

static void test_sector_erase_sequence() {
    FakeRom rom;
    auto flash = programmer(rom);
    probe(flash, rom, 24);
    rom.reads = {0x7F, 0xFF};
    test_require(flash.erase_sector(0x12ABCD),
                 "sector erase rejected successful DQ7 completion");
    require_writes(rom, {
        {0xAAA, 0xAA}, {0x555, 0x55}, {0xAAA, 0x80},
        {0xAAA, 0xAA}, {0x555, 0x55}, {0x120000, 0x30},
    }, "sector erase command sequence or 128 KiB sector alignment is wrong");
}

static void test_chip_erase_sequence() {
    FakeRom rom;
    auto flash = programmer(rom);
    probe(flash, rom, 24);
    rom.reads = {0xFF};
    test_require(flash.erase_chip(), "chip erase did not complete");
    require_writes(rom, {
        {0xAAA, 0xAA}, {0x555, 0x55}, {0xAAA, 0x80},
        {0xAAA, 0xAA}, {0x555, 0x55}, {0xAAA, 0x10},
    }, "chip erase did not use the six-cycle IS29GL command");
}

static void test_dq5_failure_resets_device() {
    FakeRom rom;
    auto flash = programmer(rom);
    probe(flash, rom, 24);
    rom.reads = {0x20, 0x20};
    test_require(!flash.program_byte(0x42, 0x80),
                 "DQ5 timeout was treated as a successful program");
    test_require(!rom.writes.empty() && rom.writes.back() == std::make_pair(0u, uint8_t{0xF0}),
                 "failed operation did not reset the flash read array");
}

static void require_sector(const ParallelRomProgrammer& flash, uint32_t address,
                           uint32_t base, uint32_t size) {
    ParallelRomSector sector{};
    test_require(flash.sector_at(address, sector) && sector.base == base && sector.size == size,
                 "CFI physical sector lookup failed");
}

static void test_mixed_geometry() {
    for (uint8_t boot : {uint8_t{2}, uint8_t{3}}) {
        FakeRom rom;
        auto flash = programmer(rom);
        // S29GL064S model 04 (bottom) and 03 (top) report the same descriptors.
        rom.reads = {'Q','R','Y',2,0,23,2,
                     7,0,0x20,0, 126,0,0,1,
                     0x40,0,'P','R','I',boot};
        test_require(flash.probe() && flash.capacity() == 0x800000u,
                     "S29GL064S mixed-sector geometry rejected");
        require_writes(rom, {{0,0xF0}, {0xAA,0x98}, {0,0xF0}},
                       "CFI probe performed unexpected/destructive commands");
        rom.writes.clear();
        if (boot == 2u) {
            require_sector(flash, 0, 0, 0x2000u);
            require_sector(flash, 0xFFFFu, 0xE000u, 0x2000u);
            require_sector(flash, 0x10000u, 0x10000u, 0x10000u);
            require_sector(flash, 0x7FFFFFu, 0x7F0000u, 0x10000u);
        } else {
            require_sector(flash, 0, 0, 0x10000u);
            require_sector(flash, 0x7EFFFFu, 0x7E0000u, 0x10000u);
            require_sector(flash, 0x7F0000u, 0x7F0000u, 0x2000u);
            require_sector(flash, 0x7FFFFFu, 0x7FE000u, 0x2000u);
        }
        const uint32_t address = boot == 2 ? 0xDFFFu : 0x7FDFFFu;
        const uint32_t base = boot == 2 ? 0xC000u : 0x7FC000u;
        rom.reads = {0xFF};
        test_require(flash.erase_sector(address), "mixed-sector erase failed");
        require_writes(rom, {{0xAAA,0xAA},{0x555,0x55},{0xAAA,0x80},
                             {0xAAA,0xAA},{0x555,0x55},{base,0x30}},
                       "mixed-sector erase did not target actual sector base");
        ParallelRomSector invalid{};
        test_require(!flash.sector_at(0x800000u, invalid) &&
                     !flash.erase_sector(0x800000u), "out-of-range physical sector accepted");
    }
}

static void test_variable_uniform_and_invalid_geometry() {
    FakeRom rom;
    auto flash = programmer(rom);
    for (uint32_t size : {4096u, 8192u, 32768u, 65536u, 131072u}) {
        const uint32_t count = 0x100000u / size - 1u;
        const uint32_t units = size / 256u;
        rom.reads = {'Q','R','Y',2,0,20,1,
                     static_cast<uint8_t>(count),static_cast<uint8_t>(count >> 8),
                     static_cast<uint8_t>(units),static_cast<uint8_t>(units >> 8)};
        test_require(flash.probe(), "valid variable uniform geometry rejected");
        require_sector(flash, 0xFFFFFu, 0x100000u - size, size);
    }
    rom.reads = {0xFF,0x00,0x55,0x01,0x7E,0x10,0x00};
    rom.writes.clear();
    rom.delays.clear();
    test_require(!flash.probe() && !flash.capacity() &&
                 flash.probe_info().status == ParallelRomProbeStatus::NoCfiSignature &&
                 flash.probe_info().signature[1] == 0x00,
                 "missing signature was not captured");
    require_writes(rom, {{0,0xF0},{0xAA,0x98},{0,0xF0},
                         {0xAAA,0xAA},{0x555,0x55},{0xAAA,0x90},{0,0xF0}},
                   "failed probe did not perform only bounded nondestructive commands");
    const auto& id = flash.probe_info().jedec_id;
    test_require(flash.probe_info().jedec_attempted && id.manufacturer == 0x01 &&
                 id.device_code_1 == 0x7E && id.device_code_2 == 0x10 &&
                 id.device_code_3 == 0x00,
                 "failed CFI probe did not capture raw JEDEC autoselect bytes");
    test_require(rom.delays == std::vector<uint32_t>{50,10,50,10,50},
                 "command mode entry/reset settling guards are missing");
    ParallelRomSector sector{};
    test_require(!flash.sector_at(0,sector) && !flash.erase_sector(0) &&
                 !flash.program_byte(0,0), "stale geometry remained after failed re-probe");
    rom.reads = {'Q','R','Y',2,0,20,1,3,0,0,4}; // 256 KiB cache overflow.
    test_require(!flash.probe() && flash.probe_info().status ==
                 ParallelRomProbeStatus::UnsupportedSectorSize, "oversized sector accepted");
    rom.reads = {'Q','R','Y',2,0,20,1,0,0,0,1}; // Region sizes do not sum.
    test_require(!flash.probe() && flash.probe_info().status ==
                 ParallelRomProbeStatus::InconsistentGeometry, "bad region total accepted");
    rom.reads = {'Q','R','Y',2,0,20,0};
    test_require(!flash.probe() && flash.probe_info().status ==
                 ParallelRomProbeStatus::InvalidRegionCount, "zero regions accepted");
    rom.reads = {'Q','R','Y',2,0,20,255};
    test_require(!flash.probe() && flash.probe_info().status ==
                 ParallelRomProbeStatus::InvalidRegionCount, "oversized region table accepted");
}

static void test_supported_capacities() {
    for (uint8_t power = 20; power <= 24; ++power) {
        FakeRom rom;
        auto flash = programmer(rom);
        probe(flash, rom, power);
    }

    FakeRom rom;
    auto flash = programmer(rom);
    rom.reads = {'Q', 'R', 'Y', 2, 0, 19, 1, 3, 0, 0, 2};
    test_require(!flash.probe() && !flash.capacity(), "unsupported sub-8-Mbit CFI device accepted");
}

int main() {
    test_byte_program_sequence();
    test_sector_erase_sequence();
    test_chip_erase_sequence();
    test_dq5_failure_resets_device();
    test_supported_capacities();
    test_mixed_geometry();
    test_variable_uniform_and_invalid_geometry();
    std::puts("parallel_rom_programmer_tests: PASS");
    return 0;
}
