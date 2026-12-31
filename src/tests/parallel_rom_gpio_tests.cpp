/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <cstdint>
#include <cstdio>

#include "hardware/gpio.h"
#include "test_hardware.h"
#include "../platform/rp2350/parallel_rom_gpio.h"
#include "../platform/rp2350/snes_bus_layout.h"
#include "test_support.h"

namespace {
bool local_mode = true;
bool usb_mode = true;
bool floating_d3 = false;
bool boot_test = false;
uint32_t read_address = 0;
bool previous_ce = true, previous_oe = true, previous_we = true;
uint64_t ce_low = 0, ce_high = 0, oe_low = 0, oe_high = 0, we_low = 0, we_high = 0;
unsigned reads = 0, writes = 0;

void require_dirs(uint64_t mask, bool output) {
    for (unsigned pin = 0; pin < sdk_test::GPIO_COUNT; ++pin)
        if (mask & (uint64_t{1} << pin))
            test_require(sdk_test::gpio_dir[pin] == output, "incorrect bus direction");
}

void on_gpio_change() {
    const uint64_t now = sdk_test::busy_wait_cycles;
    const bool ce = gpio_get(SNES_ROM_CE_N_PIN);
    const bool oe = gpio_get(SNES_ROM_RD_N_PIN);
    const bool we = gpio_get(SNES_ROM_WR_N_PIN);
    test_require(gpio_get(SNES_ADDR_OE_N_PIN) &&
                 gpio_get(SNES_CONTROL_OE_N_PIN) &&
                 gpio_get(SNES_DATA_OE_N_PIN), "standalone cycle enabled a translator");
    test_require(we || oe, "OE# and WE# asserted together");
    if (!ce && previous_ce) {
        test_require(now - ce_high >= 15, "CE# idle interval too short");
        test_require(oe && we, "CE# asserted without inactive OE#/WE#");
        require_dirs(SNES_ADDR_MASK, true);
        ce_low = now;
    }
    if (!oe && previous_oe) {
        test_require(!ce && we && now - ce_low >= 30, "read strobes out of order");
        read_address = snes_address_from_gpio(gpio_get_all64());
        test_require(read_address == 0x20 || read_address == 0x22 || read_address == 0x24 ||
                     (boot_test && read_address == 0x4E),
                     "wrong CFI read address");
        require_dirs(SNES_DATA_MASK, false);
        oe_low = now;
        ++reads;

    }
    if (!we && previous_we) {
        test_require(!ce && oe && now - ce_low >= 30 &&
                     now - oe_high >= 15, "write strobes out of order");
        require_dirs(SNES_DATA_MASK, true);
        test_require((snes_address_from_gpio(gpio_get_all64()) == 0xAA &&
                     snes_data_from_gpio(gpio_get_all64()) == 0x98) ||
                     (boot_test && snes_address_from_gpio(gpio_get_all64()) == 0 &&
                      snes_data_from_gpio(gpio_get_all64()) == 0xF0),
                     "incorrect CFI command on routed bus");
        we_low = now;
        ++writes;
    }
    if (oe && !previous_oe) {
        test_require(!ce && now - oe_low >= 75, "read ended before access interval");
        oe_high = now;
    }
    if (we && !previous_we) {
        test_require(!ce && now - we_low >= 38, "WE# pulse too short");
        require_dirs(SNES_DATA_MASK, true);
        test_require((snes_address_from_gpio(gpio_get_all64()) == 0xAA &&
                     snes_data_from_gpio(gpio_get_all64()) == 0x98) ||
                     (boot_test && snes_address_from_gpio(gpio_get_all64()) == 0 &&
                      snes_data_from_gpio(gpio_get_all64()) == 0xF0),
                     "write address/data changed before latch edge");
        we_high = now;
    }
    if (ce && !previous_ce) {
        test_require(oe && we && now - oe_high >= 15 && now - we_high >= 15,
                     "CE# released before OE#/WE# hold guard");
        ce_high = now;
    }
    previous_ce = ce;
    previous_oe = oe;
    previous_we = we;
}

void on_busy_wait() {
    // Emulate a slow flash: data is not visible until the full explicit
    // access guard has elapsed. No implicit SDK execution time in this test.
    if (!gpio_get(SNES_ROM_RD_N_PIN) &&
        sdk_test::busy_wait_cycles - oe_low >= 75) {
        const uint64_t data = snes_data_to_gpio(read_address == 0x4Eu ? 23u :
            static_cast<uint8_t>("QRY"[(read_address - 0x20u) / 2u]));
        for (unsigned pin = SNES_DATA_RAW_BASE; pin < SNES_DATA_RAW_BASE + SNES_DATA_RAW_COUNT; ++pin)
            if (!floating_d3 || pin != SNES_D3_PIN)
                sdk_test::set_gpio_level(pin, (data & (uint64_t{1} << pin)) != 0);
    }
}
}

bool snes_bus_local_mode() { return local_mode; }
bool snes_bus_usb_mode() { return usb_mode; }
void snes_bus_poll_presence() {}

int main() {
    sdk_test::reset_hardware();
    gpio_put_masked64(SNES_LOCAL_CONTROL_MASK,
                      static_cast<uint64_t>(SNES_CONTROL_STANDALONE) << SNES_LOCAL_CONTROL_BASE);
    sdk_test::set_gpio_level(SNES_I_RESET_N_PIN, true);
    sdk_test::gpio_change_hook = on_gpio_change;
    sdk_test::busy_wait_hook = on_busy_wait;
    const ParallelRomBus bus = parallel_rom_gpio_bus();
    bus.write(bus.context, 0xAA, 0x98);
    test_require(writes == 1 && sdk_test::busy_wait_cycles - ce_high >= 15,
                 "write omitted idle interval");
    require_dirs(SNES_ADDR_MASK | SNES_DATA_MASK, false);
    test_require(bus.read(bus.context, 0x20) == 0x51 && reads == 1 &&
                 sdk_test::busy_wait_cycles - ce_high >= 15,
                 "read sample or idle interval incorrect");
    require_dirs(SNES_ADDR_MASK | SNES_DATA_MASK, false);
    bus.write(bus.context, 0xAA, 0x98);
    test_require(writes == 2, "read-to-write turnaround failed");
    const auto good = bus.check_continuity(bus.context);
    test_require(good.checked && !good.failed(true) && !good.dq_mismatch() && reads == 7,
                 "good bus failed continuity check");
    floating_d3 = true;
    const auto bad = bus.check_continuity(bus.context);
    test_require(bad.checked && bad.failed(true) && bad.dq_mismatch() == 8 && reads == 13,
                 "open D3 was not identified");
    require_dirs(SNES_ADDR_MASK | SNES_DATA_MASK, false);
    for (unsigned pin = SNES_DATA_RAW_BASE; pin < SNES_DATA_RAW_BASE + SNES_DATA_RAW_COUNT; ++pin)
        test_require(!sdk_test::gpio_pullup[pin], "continuity check left DQ pulls enabled");
    const uint64_t before = sdk_test::busy_wait_cycles;
    bus.delay_us(bus.context, 10);
    test_require(sdk_test::busy_wait_cycles - before == 1500, "mode guard incorrect");
    usb_mode = false;
    local_mode = false;
    bus.write(bus.context, 0xAA, 0x98);
    test_require(writes == 2 && bus.read(bus.context, 0x20) == 0xFF && reads == 13 &&
                 !bus.check_continuity(bus.context).checked,
                 "local bus access while console owns buses");
    test_require(parallel_rom_gpio_boot_capacity() == 0, "boot CFI accessed a live console");
    local_mode = true;
    floating_d3 = false;
    boot_test = true;
    test_require(parallel_rom_gpio_boot_capacity() == 8u * 1024u * 1024u &&
                 writes == 5 && reads == 17, "boot CFI did not execute bounded query/reset");
    bus.write(bus.context, 0xAA, 0x98);
    test_require(writes == 5, "boot CFI left command permission enabled");
    std::puts("parallel_rom_gpio_tests: PASS");
}
