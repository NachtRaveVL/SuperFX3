/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "parallel_rom_gpio.h"

#include "snes_bus.h"
#include "snes_bus_layout.h"

#include "hardware/gpio.h"
#include "pico/stdlib.h"
#include "pico/time.h"

namespace {
// Standalone SIO at 150 MHz; see S29GL064S AC timings.
constexpr uint32_t CYCLES_PER_US = 150;
constexpr uint32_t BUS_IDLE_CYCLES = 15;       // 100 ns
constexpr uint32_t ADDRESS_SETUP_CYCLES = 30;  // 200 ns
constexpr uint32_t CE_SETUP_CYCLES = 30;       // 200 ns
constexpr uint32_t READ_ACCESS_CYCLES = 75;    // 500 ns
constexpr uint32_t WRITE_PULSE_CYCLES = 38;    // 253 ns
constexpr uint32_t WRITE_HOLD_CYCLES = 15;     // 100 ns
constexpr uint32_t OUTPUT_DISABLE_CYCLES = 15; // 100 ns

uint64_t cfi_write_pads = 0;
bool boot_query = false;

void local_control(uint8_t word) {
    gpio_put_masked64(SNES_LOCAL_CONTROL_MASK,
                      static_cast<uint64_t>(word) << SNES_LOCAL_CONTROL_BASE);
    gpio_set_dir_masked64(SNES_LOCAL_CONTROL_MASK, SNES_LOCAL_CONTROL_MASK);
    for (uint pin = SNES_LOCAL_CONTROL_BASE;
         pin < SNES_LOCAL_CONTROL_BASE + SNES_LOCAL_CONTROL_COUNT; ++pin)
        gpio_set_function(pin, GPIO_FUNC_SIO);
}

void set_address(uint32_t address) {
    gpio_put_masked64(SNES_ADDR_MASK, snes_address_to_gpio(address));
    gpio_set_dir_masked64(SNES_ADDR_MASK, SNES_ADDR_MASK);
}

uint8_t read_cycle(uint32_t address, uint64_t* pads = nullptr) {
    // A read-only boot probe is also safe before the console translators connect.
    if (!snes_bus_local_mode())
        return 0xFF;
    // Release RP2350 data outputs before enabling NOR outputs; all
    // cartridge-edge translators remain disabled throughout the cycle.
    local_control(SNES_CONTROL_STANDALONE);
    gpio_set_dir_masked64(SNES_DATA_MASK, 0);
    set_address(address);
    busy_wait_at_least_cycles(ADDRESS_SETUP_CYCLES);
    local_control(SNES_CONTROL_ROM_WRITE_SETUP); // CE# low, OE#/WE# high
    busy_wait_at_least_cycles(CE_SETUP_CYCLES);
    local_control(SNES_CONTROL_ROM_VERIFY); // OE# low, WE# high
    busy_wait_at_least_cycles(READ_ACCESS_CYCLES);
    const uint64_t pins = gpio_get_all64();
    if (pads)
        *pads = pins;
    const uint8_t value = snes_data_from_gpio(pins);
    local_control(SNES_CONTROL_ROM_WRITE_SETUP); // OE# high first
    busy_wait_at_least_cycles(OUTPUT_DISABLE_CYCLES);
    local_control(SNES_CONTROL_STANDALONE); // CE# high
    busy_wait_at_least_cycles(BUS_IDLE_CYCLES);
    gpio_set_dir_masked64(SNES_ADDR_MASK, 0);
    return value;
}

uint8_t read_byte(void*, uint32_t address) {
    return read_cycle(address);
}

void write_byte(void*, uint32_t address, uint8_t data) {
    snes_bus_poll_presence();
    // Abort may reset the NOR after SNES presence changes, but only while
    // translators remain isolated. Ordinary programming still requires USB mode.
    const bool isolated_reset = snes_bus_local_mode() && address == 0 && data == 0xF0;
    const bool isolated_query = boot_query && snes_bus_local_mode() &&
        address == 0xAAu && data == 0x98u;
    if (!snes_bus_usb_mode() && !isolated_reset && !isolated_query)
        return;
    local_control(SNES_CONTROL_STANDALONE);
    // Ensure NOR outputs are high-Z before MCU takes the data bus.
    busy_wait_at_least_cycles(OUTPUT_DISABLE_CYCLES);
    set_address(address);
    gpio_put_masked64(SNES_DATA_MASK, snes_data_to_gpio(data));
    gpio_set_dir_masked64(SNES_DATA_MASK, SNES_DATA_MASK);
    busy_wait_at_least_cycles(ADDRESS_SETUP_CYCLES);
    local_control(SNES_CONTROL_ROM_WRITE_SETUP); // CE# low, OE#/WE# high
    busy_wait_at_least_cycles(CE_SETUP_CYCLES);
    local_control(SNES_CONTROL_ROM_WRITE); // WE# low; address is latched
    busy_wait_at_least_cycles(WRITE_PULSE_CYCLES);
    if (address == 0xAAu && data == 0x98u)
        cfi_write_pads = gpio_get_all64();
    local_control(SNES_CONTROL_ROM_WRITE_SETUP); // WE# high; data is latched
    busy_wait_at_least_cycles(WRITE_HOLD_CYCLES);
    local_control(SNES_CONTROL_STANDALONE); // CE# high
    busy_wait_at_least_cycles(BUS_IDLE_CYCLES);
    gpio_set_dir_masked64(SNES_DATA_MASK, 0);
    gpio_set_dir_masked64(SNES_ADDR_MASK, 0);
}

uint64_t time_us(void*) {
    return time_us_64();
}

void delay_us(void*, uint32_t us) {
    busy_wait_at_least_cycles(us * CYCLES_PER_US);
}

bool available(void*) {
    snes_bus_poll_presence();
    return snes_bus_usb_mode();
}

ParallelRomContinuity check_continuity(void*) {
    ParallelRomContinuity result{};
    if (!snes_bus_usb_mode())
        return result;
    result.checked = true;
    const auto check_pads = [&result](uint64_t pins, uint32_t address, uint8_t control) {
        result.address_mismatch |= snes_address_from_gpio(pins) ^ address;
        const uint8_t actual = static_cast<uint8_t>(
            (pins & SNES_LOCAL_CONTROL_MASK) >> SNES_LOCAL_CONTROL_BASE);
        result.control_mismatch = static_cast<uint8_t>(result.control_mismatch | (actual ^ control));
        result.reset_low |= !(pins & (UINT64_C(1) << SNES_I_RESET_N_PIN));
    };
    check_pads(cfi_write_pads, 0xAAu, SNES_CONTROL_ROM_WRITE);
    result.write_data_mismatch = static_cast<uint8_t>(snes_data_from_gpio(cfi_write_pads) ^ 0x98u);

    local_control(SNES_CONTROL_STANDALONE);
    gpio_set_dir_masked64(SNES_DATA_MASK, 0);
    for (unsigned bias = 0; bias < 2; ++bias) {
        const bool up = bias != 0;
        for (uint pin = SNES_DATA_RAW_BASE; pin < SNES_DATA_RAW_BASE + SNES_DATA_RAW_COUNT; ++pin) {
            if (up) gpio_pull_up(pin);
            else gpio_pull_down(pin);
        }
        delay_us(nullptr, 10);
        (up ? result.idle_up : result.idle_down) = snes_data_from_gpio(gpio_get_all64());
        auto* selected = up ? result.selected_up : result.selected_down;
        for (uint32_t i = 0; i < 3; ++i) {
            uint64_t pads = 0;
            const uint32_t address = 0x20u + 2u * i;
            selected[i] = read_cycle(address, &pads);
            check_pads(pads, address, SNES_CONTROL_ROM_VERIFY);
        }
    }
    for (uint pin = SNES_DATA_RAW_BASE; pin < SNES_DATA_RAW_BASE + SNES_DATA_RAW_COUNT; ++pin)
        gpio_disable_pulls(pin);
    return result;
}
}

ParallelRomBus parallel_rom_gpio_bus() {
    return {nullptr, read_byte, write_byte, time_us, nullptr, delay_us, check_continuity, available};
}

uint32_t parallel_rom_gpio_boot_capacity() {
    if (!snes_bus_local_mode())
        return 0;
    // Only the two non-destructive commands are permitted before USB owns the bus.
    boot_query = true;
    write_byte(nullptr, 0, 0xF0);
    delay_us(nullptr, 50);
    write_byte(nullptr, 0xAAu, 0x98);
    delay_us(nullptr, 10);
    const bool signature = read_cycle(0x20u) == 'Q' &&
        read_cycle(0x22u) == 'R' && read_cycle(0x24u) == 'Y';
    const uint8_t exponent = signature ? read_cycle(0x4Eu) : 0;
    write_byte(nullptr, 0, 0xF0);
    delay_us(nullptr, 50);
    boot_query = false;
    return exponent >= 20u && exponent <= 24u ? 1u << exponent : 0u;
}
