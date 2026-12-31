#include <cstdio>
#include "../storage/fx3_qspi_layout.h"
#include "../storage/fx3_save_journal.h"
#include "test_support.h"

int main() {
    using namespace fx3_qspi;
    for (uint32_t physical = MIN_FLASH_SIZE; physical <= MAX_PHYSICAL_SIZE; physical *= 2u)
        for (uint32_t nor = MIB; nor <= 16u * MIB; nor *= 2u) {
            const Layout value = make_layout(physical, nor);
            test_require(value.valid(), "valid flash geometry rejected");
            test_require(value.rom_size == nor || value.rom_offset ==
                         (physical >= 2u * MIB ? MIB : 128u * KIB + 2u * SAVE_SLOT_SIZE),
                         "ROM prefix did not use available space");
            test_require(value.save_size / SAVE_SLOT_SIZE >= 2u, "journal lost atomic replacement");
            test_require(value.flash_size <= MAX_XIP_SIZE, "CS0 XIP overflow");
        }
    test_require(make_layout(512u * KIB, 8u * MIB).rom_size == 120u * KIB,
                 "small-device layout changed");
    test_require(make_layout(16u * MIB, 8u * MIB).rom_offset == 8u * MIB,
                 "larger chip failed to reserve the full NOR-sized ROM");
    test_require(!make_layout(3u * MIB, 8u * MIB).valid() &&
                 !make_layout(256u * KIB, 8u * MIB).valid() &&
                 !make_layout(4u * MIB, 0).valid(), "invalid capacity accepted");
    std::puts("qspi_layout_tests: PASS");
}
