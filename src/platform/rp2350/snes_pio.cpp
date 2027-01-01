/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#include <atomic>

#include "snes_pio.h"
// Generated from snes_bus.pio by pico_generate_pio_header(); do not hand-maintain.
#include "snes_bus.pio.h"
#include "snes_bus_layout.h"
#include "audio/fx3_audio_stream.h"
#include "video/fx3_video_stream.h"
#include "fx_sync.h"
#include "qspi_bus.h"

#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "hardware/pio_instructions.h"
#include "pico.h"
#include "pico/sync.h"
#include "pico/stdlib.h"
#include "hardware/structs/scb.h"
#include "hardware/structs/systick.h"
#include "hardware/structs/m33_eppb.h"
#include "hardware/regs/addressmap.h"

#ifndef SNES_FX3
#error "This firmware requires PICO_BOARD=snes_fx3"
#endif

static constexpr bool NOR_ONLY = SUPERFX3_NOR_ONLY != 0;
static constexpr uint32_t READ_RESPONSE_CONTROL_SHIFT = 9;
static constexpr uint32_t READ_RESPONSE_PINDIRS_SHIFT = 16;
static constexpr uint32_t PRIORITY_READ_ACK = 1u << 31;
static bool g_priority = false;
static uint32_t g_last_priority_response = 0;
static bool g_write_pending = false;
static uint32_t g_pending_write = 0;
static constexpr uint32_t PRIORITY_SRAM_BANK_MASK = 0x555400u;
static constexpr uint32_t PRIORITY_SRAM_BANK_VALUE = 0x150000u;
static constexpr uint32_t PRIORITY_POLL_COUNT = 128u;

static_assert(NUM_BANK0_GPIOS >= 48, "SuperFX3 requires the 48-GPIO RP2350B package.");
static_assert(NUM_PIOS >= 3, "SuperFX3 requires all three RP2350 PIO blocks.");
static_assert(PICO_PIO_USE_GPIO_BASE == 1, "SuperFX3 requires RP2350B PIO GPIO-base support.");

static std::atomic<bool> g_reset_pending {false};
static std::atomic<bool> g_queue_fault {false};
static std::atomic<bool> g_read_deadline_fault {false};
static std::atomic<bool> g_pio_started {false};
static std::atomic<bool> g_pio_paused {true};
static std::atomic<bool> g_rom_blocked {false};

static SuperFx* g_fx = nullptr;
static SnesRomMap g_rom_map = SnesRomMap::Fx3Physical;
static uint32_t g_ram_size = 128u * 1024u;
static uint32_t g_ram_mask = (128u * 1024u) - 1u;
static std::atomic<uint8_t>* g_direct_ram = nullptr;
static uint32_t g_direct_ram_capacity = 0;
static std::atomic<uint8_t>* g_native_ram = nullptr;
// SRAM-resident tables avoid XIP and routed-bit reconstruction on the bus deadline.
alignas(4) static uint16_t g_addr_low[256];
alignas(4) static uint32_t g_addr_mid[256];
alignas(4) static uint8_t g_addr_high[256];
alignas(4) static uint32_t g_priority_response[256];
alignas(4) static uint8_t g_data_decode[256];

void snes_pio_bind_ram(std::atomic<uint8_t>* ram, uint32_t capacity) {
    g_direct_ram = ram;
    g_direct_ram_capacity = capacity;
    g_native_ram = capacity >= g_ram_size ? ram : nullptr;
}

static void snes_init_fast_tables() {
    for (uint32_t i = 0; i < 256; ++i) {
        g_addr_low[i] = static_cast<uint16_t>(snes_unpack_address_raw(i) & 0x1FFFFu);
        g_addr_mid[i] = snes_unpack_address_raw(i << 8) & 0x1FFFFu;
        g_addr_high[i] = static_cast<uint8_t>(snes_unpack_address_raw(i << 16) & 0x1FFFFu);
        g_priority_response[i] = 1u | (static_cast<uint32_t>(snes_pack_data_raw(static_cast<uint8_t>(i))) << 1) | (0xFFu << 9);
        g_data_decode[i] = snes_unpack_data_raw(static_cast<uint8_t>(i));
    }
}

static __force_inline uint32_t snes_fast_offset(uint32_t raw) {
    return g_addr_low[raw & 0xFFu] | g_addr_mid[(raw >> 8) & 0xFFu] |
           g_addr_high[(raw >> 16) & 0xFFu];
}

// A22=0, A15=0, A14=A13=1: only banks $00-$3F/$80-$BF, $6000-$7FFF.
static __force_inline bool snes_native_mmio(uint32_t raw) {
    return (raw & 0x100054u) == 0x14u;
}

static __force_inline bool snes_native_register_window(uint32_t raw) {
    return (raw & 0x100055u) == 0x15u;
}

static __force_inline uint8_t snes_fast_ram_read(uint32_t offset) {
    // Native FX3 always grants the SNES RAM reads, even while GSU is running.
    return g_native_ram ? g_native_ram[offset].load(std::memory_order_relaxed) : fx_sync_cpu_ram_read(offset);
}

void snes_pio_set_rom_map(SnesRomMap map, uint32_t ram_size) {
    g_rom_map = map;
    g_ram_size = ram_size <= 128u * 1024u ? ram_size : 128u * 1024u;
    g_ram_mask = g_ram_size ? g_ram_size - 1u : 0u;
    g_native_ram = g_direct_ram_capacity >= g_ram_size ? g_direct_ram : nullptr;
}

static uint g_control_sm = 0;
static uint g_write_address_sm = 0;
static uint g_write_trigger_sm = 0;
static uint g_write_capture_sm = 0;
static uint g_reset_sm = 0;
static uint g_read_sm = 0;
static uint g_route_sm = 0;
static uint g_nor_select_sm = 0;
static uint g_nor_ce_sm = 0;
static uint g_nor_data_oe_sm = 0;

static uint g_control_offset = 0;
static uint g_write_address_offset = 0;
static uint g_write_trigger_offset = 0;
static uint g_write_capture_offset = 0;
static uint g_reset_offset = 0;
static uint g_read_offset = 0;
static uint g_route_offset = 0;
static uint g_nor_select_offset = 0;
static uint g_nor_ce_offset = 0;
static uint g_priority_data_offset = 0;

static pio_sm_config g_control_config {};
static pio_sm_config g_write_address_config {};
static pio_sm_config g_write_trigger_config {};
static pio_sm_config g_write_capture_config {};
static pio_sm_config g_reset_config {};
static pio_sm_config g_read_config {};
static pio_sm_config g_route_config {};
static pio_sm_config g_nor_select_config {};
static pio_sm_config g_nor_ce_config {};
static pio_sm_config g_nor_data_oe_config {};

static uint g_read_control_dma = 0;
static uint g_write_trigger_dma = 0;
static uint g_write_address_dma = 0;
static dma_channel_config g_read_control_dma_config {};
static dma_channel_config g_write_trigger_dma_config {};
static dma_channel_config g_write_address_dma_config {};

static critical_section_t g_pio_gate;

// Returns whether a bank participates in the normal GSU CPU-visible mapping.
static __force_inline bool snes_is_gsu_bank(uint8_t bank) {
    return bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF);
}

static __force_inline bool snes_has_fx3_audio_map() {
    return g_rom_map == SnesRomMap::Fx3 || g_rom_map == SnesRomMap::Fx3Physical;
}

// Returns whether an address is inside the active GSU/FX3 register window.
static __force_inline bool snes_is_gsu_register(const SuperFx& fx, uint32_t address) {
    const uint8_t bank = static_cast<uint8_t>(address >> 16);
    if (!snes_is_gsu_bank(bank))
        return false;
    if (fx.config().chip == FxChip::FX3 && g_rom_map == SnesRomMap::ExHiRom &&
        (bank & 0x7Fu) >= 0x20u)
        return false; // HiROM SRAM must not be overlaid by FX3 register mirrors.

    const uint16_t addr = static_cast<uint16_t>(address);
    if (fx.config().chip == FxChip::FX3)
        return addr >= 0x7000 && addr <= 0x7FFF && (addr & 0x0300) != 0x0300;

    return addr >= 0x3000 && addr <= 0x3FFF;
}

// Maps a SNES address to the linear shared-RAM offset used by the core.
static __force_inline bool snes_gsu_ram_offset(const SuperFx& fx, uint32_t address, uint32_t& offset) {
    const uint8_t bank = static_cast<uint8_t>(address >> 16);
    const uint16_t addr = static_cast<uint16_t>(address);

    if (fx.config().chip == FxChip::FX3 && g_rom_map == SnesRomMap::ExLoRom) {
        // Extended LoROM needs the upper halves of $70/$71 for unique ROM.
        if ((bank & 0x7Fu) >= 0x70u && (bank & 0x7Fu) <= 0x7Du && addr < 0x8000u) {
            offset = ((static_cast<uint32_t>(bank & 3u) << 15) | addr);
            if (g_ram_size)
                offset &= g_ram_mask;
            return g_ram_size != 0;
        }
        return false;
    }
    if (fx.config().chip == FxChip::FX3 && g_rom_map == SnesRomMap::ExHiRom) {
        if ((bank & 0x7Fu) >= 0x20u && (bank & 0x7Fu) <= 0x3Fu &&
            addr >= 0x6000u && addr < 0x8000u) {
            offset = (static_cast<uint32_t>(bank & 15u) << 13) | (addr & 0x1FFFu);
            if (g_ram_size)
                offset &= g_ram_mask;
            return g_ram_size != 0;
        }
        return false;
    }

    if (bank == 0x70 || bank == 0x71) {
        offset = (static_cast<uint32_t>(bank - 0x70) << 16) | addr;
        if (g_ram_size)
            offset &= g_ram_mask;
        return g_ram_size != 0;
    }

    if (fx.config().chip == FxChip::FX3)
        return false;

    if ((bank <= 0x3E || (bank >= 0x80 && bank <= 0xBE)) &&
        addr >= 0x6000 && addr <= 0x7FFF) {
        offset = addr - 0x6000;
        if (g_ram_size)
            offset &= g_ram_mask;
        return g_ram_size != 0;
    }

    if (bank == 0xF0 || bank == 0xF1) {
        offset = (static_cast<uint32_t>(bank - 0xF0) << 16) | addr;
        if (g_ram_size)
            offset &= g_ram_mask;
        return g_ram_size != 0;
    }
    return false;
}

static __force_inline uint32_t snes_read_response(uint8_t data) {
    if (g_priority) return g_priority_response[data];
    return 1u |
           (static_cast<uint32_t>(snes_pack_data_raw(data)) << 1) |
           (static_cast<uint32_t>(SNES_CONTROL_SERVICE_READ) << READ_RESPONSE_CONTROL_SHIFT) |
           (0xFFu << READ_RESPONSE_PINDIRS_SHIFT);
}

// Both bus IRQs share one priority; polling masks them as a pair. Only
// core 0 consumes this captured slot, including read-after-write handling.
static __force_inline uint32_t snes_capture_write() {
    if (!g_write_pending) {
        g_pending_write = pio_sm_get(pio1, g_write_capture_sm);
        g_write_pending = true;
    }
    return g_pending_write;
}

static __force_inline void snes_finish_write() {
    g_write_pending = false;
    pio_interrupt_clear(pio1, 1);
}

static __force_inline bool snes_priority_write_offset(uint32_t captured, uint32_t& offset) {
    const uint32_t raw = captured >> SNES_CAPTURE_ADDR_RAW_SHIFT;
    if ((raw & PRIORITY_SRAM_BANK_MASK) != PRIORITY_SRAM_BANK_VALUE)
        return false;
    offset = snes_fast_offset(raw) & g_ram_mask;
    return true;
}

static __force_inline void snes_priority_forward_ram(uint32_t offset) {
    if (!pio_interrupt_get(pio1, 1) || pio_interrupt_get(pio1, 2) ||
        g_reset_pending.load(std::memory_order_acquire))
        return;
    uint32_t pending_offset;
    const uint32_t captured = snes_capture_write();
    if (snes_priority_write_offset(captured, pending_offset) && pending_offset == offset) {
        // Commit only the matching earlier write. Unrelated writes can wait.
        fx_sync_priority_ram_write(offset, g_data_decode[static_cast<uint8_t>(captured)], g_native_ram);
        snes_finish_write();
    }
}

// A native response expires at /RD release. Retire its FIFO word before
// acknowledging the PIO timeout; a stale response must never drive a later read.
static __force_inline void snes_priority_late(uint32_t response) {
    pio_sm_clear_fifos(pio2, g_read_sm);
    if (response & 1u) {
        g_read_deadline_fault.store(true, std::memory_order_release);
        gpio_put(SNES_O_RESET_N_PIN, 0);
    }
    pio_interrupt_clear(pio2, 1);
}

static __force_inline void snes_read_reply(uint32_t response) {
    if (!g_priority) {
        pio_sm_put(pio2, g_read_sm, response);
        return;
    }
    g_last_priority_response = response;
    if (pio_interrupt_get(pio2, 1))
        snes_priority_late(response);
    else
        pio_sm_put(pio2, g_read_sm, response | PRIORITY_READ_ACK);
}

static __force_inline bool snes_read_pending() {
    if (pio_interrupt_get(pio2, 0))
        return true;
    if (g_priority && pio_interrupt_get(pio2, 1))
        snes_priority_late(g_last_priority_response);
    return false;
}

static void __not_in_flash_func(snes_control_irq_handler)();

static void __not_in_flash_func(snes_read_irq_handler)() {
    if (!snes_read_pending())
        return;

    const uint64_t gpio = gpio_get_all64();
    pio_interrupt_clear(pio2, 0);
    uint32_t response = 0;

    if (g_fx && !g_pio_paused.load(std::memory_order_acquire)) {
        // Native selected ROM cycles never reach this handler.
        constexpr uint64_t read_guard = (1ULL << SNES_PRES_PIN) |
                                        (1ULL << SNES_I_RESET_N_PIN) |
                                        (1ULL << SNES_I_WR_N_PIN);
        if (g_priority && (gpio & read_guard) != read_guard) {
            snes_read_reply(0);
            return;
        }
        if (g_priority && g_ram_size && snes_has_fx3_audio_map() && !(gpio & (1ULL << SNES_I_SRAM_SEL_N_PIN))) {
            const uint32_t offset = snes_fast_offset(static_cast<uint32_t>(gpio >> SNES_ADDR_RAW_BASE)) & g_ram_mask;
            snes_priority_forward_ram(offset);
            snes_read_reply(g_priority_response[snes_fast_ram_read(offset)]);
            return;
        }
        if (g_priority && snes_has_fx3_audio_map()) {
            const uint32_t raw = static_cast<uint32_t>(gpio >> SNES_ADDR_RAW_BASE);
            if (!snes_native_mmio(raw)) {
                snes_read_reply(0);
                return;
            }
            // Only an earlier MMIO write can change this register/HDMA result;
            // do not wait for an unrelated RAM or system write.
            if (pio_interrupt_get(pio1, 1) &&
                snes_native_register_window(snes_capture_write() >> SNES_CAPTURE_ADDR_RAW_SHIFT))
                snes_control_irq_handler();
            const uint16_t addr = static_cast<uint16_t>(snes_fast_offset(raw));
            uint8_t data;
            if (addr < 0x7000u)
                data = fx3_audio_hdma_read(addr);
            else if (addr >= fx3_audio::MMIO_BASE && addr <= fx3_audio::MMIO_END)
                data = fx3_audio_host_read(addr);
            else if (addr >= fx3_video::MMIO_BASE && addr <= fx3_video::MMIO_END)
                data = fx3_video_host_read(addr);
            else if ((addr & 0x0300u) == 0x0300u)
                data = 0xFF;
            else
                data = fx_sync_priority_cpu_read(addr);
            snes_read_reply(g_priority_response[data]);
            return;
        }
        const uint32_t address = snes_address_from_gpio(gpio);
        const uint8_t bank = static_cast<uint8_t>(address >> 16);
        const uint16_t addr = static_cast<uint16_t>(address);
        uint32_t ram_offset = 0;

        if (g_fx->config().chip == FxChip::FX3 && snes_has_fx3_audio_map() &&
            snes_is_gsu_bank(bank) &&
            fx3_audio_mmio_address(address)) {
            response = snes_read_response(fx3_audio_host_read(addr));
        } else if (g_fx->config().chip == FxChip::FX3 && snes_has_fx3_audio_map() &&
                   snes_is_gsu_bank(bank) &&
                   fx3_audio_hdma_address(address)) {
            response = snes_read_response(fx3_audio_hdma_read(addr));
        } else if (g_fx->config().chip == FxChip::FX3 && snes_has_fx3_audio_map() &&
                   snes_is_gsu_bank(bank) && fx3_video_mmio_address(address)) {
            response = snes_read_response(fx3_video_host_read(addr));
        } else if (snes_is_gsu_register(*g_fx, address)) {
            response = snes_read_response(g_priority ? fx_sync_priority_cpu_read(addr) : fx_sync_cpu_read(addr));
        } else if (snes_gsu_ram_offset(*g_fx, address, ram_offset)) {
            response = snes_read_response(fx_sync_cpu_ram_read(ram_offset));
        } else if (snes_is_gsu_bank(bank) && g_fx->config().chip == FxChip::FX3 &&
                   (addr & 0xF000u) == 0x7000u) {
            response = snes_read_response(0xFF);
        } else if (g_fx->config().chip != FxChip::FX3 &&
                   g_rom_blocked.load(std::memory_order_acquire) &&
                   !gpio_get(SNES_I_CART_N_PIN)) {
            response = snes_read_response(fx_sync_blocked_rom_value(address));
        }
    }

    snes_read_reply(response);
}

static void __not_in_flash_func(snes_control_irq_handler)() {
    if (pio_interrupt_get(pio1, 2)) {
        pio_interrupt_clear(pio1, 2);
        g_reset_pending.store(true, std::memory_order_release);
    }

    if (!pio_interrupt_get(pio1, 1))
        return;

    const uint32_t captured = snes_capture_write();

    if (g_fx && !g_pio_paused.load(std::memory_order_acquire) &&
        gpio_get(SNES_I_RESET_N_PIN)) {
        if (g_reset_pending.load(std::memory_order_acquire) && !snes_pio_service_reset()) {
            g_queue_fault.store(true, std::memory_order_release);
            gpio_put(SNES_O_RESET_N_PIN, 0);
            snes_finish_write();
            return;
        }

        const uint32_t raw_address = captured >> SNES_CAPTURE_ADDR_RAW_SHIFT;
        const uint8_t raw_data = static_cast<uint8_t>(captured >> SNES_CAPTURE_DATA_SHIFT);
        uint32_t native_offset = 0;
        if (g_priority && g_ram_size && snes_has_fx3_audio_map() &&
            snes_priority_write_offset(captured, native_offset)) {
            fx_sync_priority_ram_write(native_offset, g_data_decode[raw_data], g_native_ram);
            snes_finish_write();
            return;
        }
        if (g_priority && snes_has_fx3_audio_map()) {
            if (snes_native_register_window(raw_address)) {
                const uint16_t addr = static_cast<uint16_t>(snes_fast_offset(raw_address));
                const uint8_t data = g_data_decode[raw_data];
                if (addr >= fx3_audio::MMIO_BASE && addr <= fx3_audio::MMIO_END)
                    fx3_audio_host_write(addr, data);
                else if (addr >= fx3_video::MMIO_BASE && addr <= fx3_video::MMIO_END)
                    fx3_video_host_write(addr, data);
                else if ((addr & 0x0300u) != 0x0300u && !fx_sync_priority_cpu_write(addr, data)) {
                    g_queue_fault.store(true, std::memory_order_release);
                    gpio_put(SNES_O_RESET_N_PIN, 0);
                }
            }
            snes_finish_write();
            return;
        }
        const uint32_t address = snes_unpack_address_raw(raw_address);
        const uint8_t data = g_data_decode[raw_data];
        const uint16_t addr = static_cast<uint16_t>(address);
        uint32_t ram_offset = 0;

        const uint8_t bank = static_cast<uint8_t>(address >> 16);
        if (g_fx->config().chip == FxChip::FX3 && snes_has_fx3_audio_map() &&
            snes_is_gsu_bank(bank) &&
            fx3_audio_mmio_address(address)) {
            fx3_audio_host_write(addr, data);
        } else if (g_fx->config().chip == FxChip::FX3 && snes_has_fx3_audio_map() &&
                   snes_is_gsu_bank(bank) && fx3_video_mmio_address(address)) {
            fx3_video_host_write(addr, data);
        } else if (snes_is_gsu_register(*g_fx, address)) {
            if (!fx_sync_cpu_write(addr, data)) {
                g_queue_fault.store(true, std::memory_order_release);
                gpio_put(SNES_O_RESET_N_PIN, 0);
            }
        } else if (snes_gsu_ram_offset(*g_fx, address, ram_offset)) {
            fx_sync_cpu_ram_write(ram_offset, data);
        }
    }

    snes_finish_write();
}

static uint64_t g_sd_irq_mask = 0;
static uint32_t g_sd_systick = 0;
static uint32_t g_sd_exception_pending = 0;

static void __not_in_flash_func(snes_sd_read_irq_handler)() {
    if (!snes_read_pending())
        return;
    const uint64_t gpio = gpio_get_all64();
    pio_interrupt_clear(pio2, 0);
    constexpr uint64_t read_guard = (1ULL << SNES_PRES_PIN) |
                                    (1ULL << SNES_I_RESET_N_PIN) |
                                    (1ULL << SNES_I_WR_N_PIN);
    if (g_priority && (gpio & read_guard) != read_guard) {
        snes_read_reply(0);
        return;
    }
    if (g_priority && g_ram_size && snes_has_fx3_audio_map() && !(gpio & (1ULL << SNES_I_SRAM_SEL_N_PIN))) {
        const uint32_t offset = snes_fast_offset(static_cast<uint32_t>(gpio >> SNES_ADDR_RAW_BASE)) & g_ram_mask;
        snes_priority_forward_ram(offset);
        snes_read_reply(g_priority_response[snes_fast_ram_read(offset)]);
        return;
    }
    if (g_priority && snes_has_fx3_audio_map() &&
        !snes_native_mmio(static_cast<uint32_t>(gpio >> SNES_ADDR_RAW_BASE))) {
        snes_read_reply(0);
        return;
    }
    const uint32_t address = g_priority && snes_has_fx3_audio_map() ?
        static_cast<uint16_t>(snes_fast_offset(static_cast<uint32_t>(gpio >> SNES_ADDR_RAW_BASE))) :
        snes_address_from_gpio(gpio);
    const uint8_t bank = static_cast<uint8_t>(address >> 16);
    const uint16_t addr = static_cast<uint16_t>(address);
    uint32_t offset = 0;
    uint32_t response = 0;
    if (snes_is_gsu_bank(bank) && fx3_audio_mmio_address(address))
        response = snes_read_response(fx3_audio_host_read(addr));
    else if (snes_is_gsu_bank(bank) && fx3_audio_hdma_address(address))
        response = snes_read_response(fx3_audio_hdma_read(addr));
    else if (snes_is_gsu_bank(bank) && fx3_video_mmio_address(address))
        response = snes_read_response(fx3_video_host_read(addr));
    else if (snes_is_gsu_register(*g_fx, address))
        response = snes_read_response(fx_sync_sd_cpu_read(addr));
    else if (snes_gsu_ram_offset(*g_fx, address, offset))
        response = snes_read_response(fx_sync_sd_ram_read(offset));
    else if (snes_is_gsu_bank(bank) && (addr & 0xF000u) == 0x7000u)
        response = snes_read_response(0xFF);
    snes_read_reply(response);
}

static void __not_in_flash_func(snes_sd_control_irq_handler)() {
    if (pio_interrupt_get(pio1, 2)) {
        pio_interrupt_clear(pio1, 2);
        fx_sync_sd_reset();
        fx3_audio_request_reset();
        fx3_video_request_reset();
    }
    if (!pio_interrupt_get(pio1, 1))
        return;
    const uint32_t captured = snes_capture_write();
    if (gpio_get(SNES_I_RESET_N_PIN)) {
        const uint32_t raw = captured >> SNES_CAPTURE_ADDR_RAW_SHIFT;
        const uint8_t data = g_data_decode[static_cast<uint8_t>(captured)];
        uint32_t native_offset;
        if (g_priority && g_ram_size && snes_has_fx3_audio_map() &&
            snes_priority_write_offset(captured, native_offset)) {
            fx_sync_priority_ram_write(native_offset, data, g_native_ram);
            snes_finish_write();
            return;
        }
        if (g_priority && snes_has_fx3_audio_map() && !snes_native_register_window(raw)) {
            snes_finish_write();
            return;
        }
        const uint32_t address = g_priority && snes_has_fx3_audio_map() ?
            static_cast<uint16_t>(snes_fast_offset(raw)) : snes_unpack_address_raw(raw);
        const uint8_t bank = static_cast<uint8_t>(address >> 16);
        const uint16_t addr = static_cast<uint16_t>(address);
        uint32_t offset = 0;
        if (snes_is_gsu_bank(bank) && fx3_audio_mmio_address(address))
            fx3_audio_host_write(addr, data);
        else if (snes_is_gsu_bank(bank) && fx3_video_mmio_address(address))
            fx3_video_host_write(addr, data);
        else if (snes_is_gsu_register(*g_fx, address)) {
            if (!fx_sync_sd_cpu_write(addr, data)) {
                g_queue_fault.store(true, std::memory_order_release);
                gpio_put(SNES_O_RESET_N_PIN, 0);
            }
        } else if (snes_gsu_ram_offset(*g_fx, address, offset))
            fx_sync_sd_ram_write(offset, data);
    }
    snes_finish_write();
}

void __not_in_flash_func(snes_pio_priority_poll)() {
    if (!g_priority || g_pio_paused.load(std::memory_order_acquire))
        return;
    const uint read_irq = pio_get_irq_num(pio2, 0);
    const uint write_irq = pio_get_irq_num(pio1, 0);
    const bool read_enabled = irq_is_enabled(read_irq);
    const bool write_enabled = irq_is_enabled(write_irq);
    irq_set_enabled(read_irq, false);
    irq_set_enabled(write_irq, false);
    for (uint32_t poll = 0; poll < PRIORITY_POLL_COUNT; ++poll) {
        if (pio_interrupt_get(pio2, 0)) {
            if (pio_interrupt_get(pio1, 2))
                snes_control_irq_handler();
            snes_read_irq_handler();
        } else if (pio_interrupt_get(pio2, 1)) {
            snes_read_irq_handler();
        }
        if ((pio_interrupt_get(pio1, 1) || pio_interrupt_get(pio1, 2)) &&
            !pio_interrupt_get(pio2, 0))
            snes_control_irq_handler();
        if (g_read_deadline_fault.load(std::memory_order_relaxed) ||
            g_queue_fault.load(std::memory_order_relaxed))
            break;
    }
    irq_set_enabled(write_irq, write_enabled);
    irq_set_enabled(read_irq, read_enabled);
}

bool snes_pio_queue_fault() { return g_queue_fault.load(std::memory_order_acquire); }
bool snes_pio_read_deadline_fault() { return g_read_deadline_fault.load(std::memory_order_acquire); }

bool snes_pio_sd_begin() {
    if (NOR_ONLY || !g_pio_started.load(std::memory_order_acquire) ||
        g_pio_paused.load(std::memory_order_acquire) ||
        g_reset_pending.load(std::memory_order_acquire) || !snes_has_fx3_audio_map())
        return false;
#ifndef SUPERFX3_TEST
    if (scb_hw->vtor < SRAM_BASE || scb_hw->vtor > SRAM_END - 512u ||
        eppb_hw->nmi_mask[0] || eppb_hw->nmi_mask[1])
        return false;
#endif
    const uint32_t interrupts = save_and_disable_interrupts();
    if (!fx_sync_sd_begin()) {
        restore_interrupts(interrupts);
        return false;
    }
    g_sd_irq_mask = 0;
    for (uint irq = 0; irq < NUM_IRQS; ++irq) {
        if (irq_is_enabled(irq))
            g_sd_irq_mask |= uint64_t{1} << irq;
        irq_set_enabled(irq, false);
    }
    g_sd_systick = systick_hw->csr;
    systick_hw->csr = 0;
    // Disabling SysTick does not clear an already-pending system exception.
    g_sd_exception_pending = scb_hw->icsr &
        (M33_ICSR_PENDSTSET_BITS | M33_ICSR_PENDSVSET_BITS);
    scb_hw->icsr = M33_ICSR_PENDSTCLR_BITS | M33_ICSR_PENDSVCLR_BITS;
    const uint read_irq = pio_get_irq_num(pio2, 0);
    const uint control_irq = pio_get_irq_num(pio1, 0);
    irq_remove_handler(read_irq, snes_read_irq_handler);
    irq_remove_handler(control_irq, snes_control_irq_handler);
    irq_set_exclusive_handler(read_irq, snes_sd_read_irq_handler);
    irq_set_exclusive_handler(control_irq, snes_sd_control_irq_handler);
    irq_set_enabled(read_irq, true);
    irq_set_enabled(control_irq, true);
    restore_interrupts(interrupts);
    return true;
}

void snes_pio_sd_end() {
    const uint32_t interrupts = save_and_disable_interrupts();
    const uint read_irq = pio_get_irq_num(pio2, 0);
    const uint control_irq = pio_get_irq_num(pio1, 0);
    irq_remove_handler(read_irq, snes_sd_read_irq_handler);
    irq_remove_handler(control_irq, snes_sd_control_irq_handler);
    irq_set_exclusive_handler(read_irq, snes_read_irq_handler);
    irq_set_exclusive_handler(control_irq, snes_control_irq_handler);
    systick_hw->csr = g_sd_systick;
    scb_hw->icsr = g_sd_exception_pending;
    for (uint irq = 0; irq < NUM_IRQS; ++irq)
        irq_set_enabled(irq, (g_sd_irq_mask & (uint64_t{1} << irq)) != 0);
    restore_interrupts(interrupts);
}

static bool snes_claim_sm(PIO pio, uint& sm) {
    const int claimed = pio_claim_unused_sm(pio, false);
    if (claimed < 0)
        return false;
    sm = static_cast<uint>(claimed);
    return true;
}

static bool snes_add_program(PIO pio, const pio_program_t* program, uint& offset) {
    if (!pio_can_add_program(pio, program))
        return false;
    const int loaded = pio_add_program(pio, program);
    if (loaded < 0)
        return false;
    offset = static_cast<uint>(loaded);
    return true;
}

static bool snes_claim_dma(uint& channel) {
    const int claimed = dma_claim_unused_channel(false);
    if (claimed < 0)
        return false;
    channel = static_cast<uint>(claimed);
    return true;
}

static dma_channel_config snes_dma_config(uint channel, uint dreq) {
    dma_channel_config config = dma_channel_get_default_config(channel);
    channel_config_set_transfer_data_size(&config, DMA_SIZE_32);
    channel_config_set_read_increment(&config, false);
    channel_config_set_write_increment(&config, false);
    channel_config_set_high_priority(&config, true);
    channel_config_set_dreq(&config, dreq);
    return config;
}

static void snes_start_dma() {
    if (NOR_ONLY)
        return;
    if (!g_priority) dma_channel_configure(
        g_read_control_dma, &g_read_control_dma_config,
        &pio0->txf[g_control_sm], &pio2->rxf[g_read_sm],
        dma_encode_endless_transfer_count(), true
    );
    dma_channel_configure(
        g_write_trigger_dma, &g_write_trigger_dma_config,
        &pio0->txf[g_write_address_sm], &pio1->rxf[g_write_trigger_sm],
        dma_encode_endless_transfer_count(), true
    );
    dma_channel_configure(
        g_write_address_dma, &g_write_address_dma_config,
        &pio1->txf[g_write_capture_sm], &pio0->rxf[g_write_address_sm],
        dma_encode_endless_transfer_count(), true
    );
}

static void snes_abort_dma() {
    if (NOR_ONLY)
        return;
    if (!g_priority) dma_channel_abort(g_read_control_dma);
    dma_channel_abort(g_write_trigger_dma);
    dma_channel_abort(g_write_address_dma);
}

static void snes_local_control_sio(uint8_t word) {
    const uint64_t values = static_cast<uint64_t>(word) << SNES_LOCAL_CONTROL_BASE;
    gpio_put_masked64(SNES_LOCAL_CONTROL_MASK, values);
    gpio_set_dir_masked64(SNES_LOCAL_CONTROL_MASK, SNES_LOCAL_CONTROL_MASK);
    for (uint pin = SNES_LOCAL_CONTROL_BASE;
         pin < SNES_LOCAL_CONTROL_BASE + SNES_LOCAL_CONTROL_COUNT; ++pin) {
        gpio_set_function(pin, GPIO_FUNC_SIO);
    }
}

static void snes_disable_transaction_sms(bool keep_reset) {
    pio_sm_set_enabled(pio0, g_control_sm, false);
    if (NOR_ONLY) {
        pio_sm_set_enabled(pio0, g_nor_ce_sm, false);
        pio_sm_set_enabled(pio0, g_nor_data_oe_sm, false);
        pio_sm_set_enabled(pio2, g_nor_select_sm, false);
    } else {
        if (g_priority) {
            pio_sm_set_enabled(pio0, g_nor_ce_sm, false);
            pio_sm_set_enabled(pio0, g_nor_data_oe_sm, false);
            pio_sm_set_enabled(pio1, g_nor_select_sm, false);
            pio_sm_set_enabled(pio2, g_route_sm, false);
        }
        pio_sm_set_enabled(pio0, g_write_address_sm, false);
        pio_sm_set_enabled(pio1, g_write_trigger_sm, false);
        pio_sm_set_enabled(pio1, g_write_capture_sm, false);
    }
    pio_sm_set_enabled(pio2, g_read_sm, false);
    if (!keep_reset)
        pio_sm_set_enabled(pio1, g_reset_sm, false);
}

void snes_pio_request_rom_ownership(bool blocked) {
    g_rom_blocked.store(blocked, std::memory_order_release);
}

void snes_pio_sync_rom_ownership() {
    // The routed read path snapshots this state in the CPU service handler.
}

static void snes_pio_isolate(uint8_t control_word, bool keep_reset) {
    if (!g_pio_started.load(std::memory_order_acquire))
        return;

    critical_section_enter_blocking(&g_pio_gate);
    g_pio_paused.store(true, std::memory_order_release);
    snes_disable_transaction_sms(keep_reset);
    snes_abort_dma();

    pio_sm_clear_fifos(pio0, g_control_sm);
    if (NOR_ONLY) {
        pio_interrupt_clear(pio2, 4);
        pio_interrupt_clear(pio2, 5);
    } else {
        pio_sm_clear_fifos(pio0, g_write_address_sm);
        pio_sm_clear_fifos(pio1, g_write_trigger_sm);
        pio_sm_clear_fifos(pio1, g_write_capture_sm);
    }
    pio_sm_clear_fifos(pio2, g_read_sm);
    g_write_pending = false;
    if (g_priority) {
        pio_interrupt_clear(pio1, 4);
        pio_interrupt_clear(pio2, 5);
        pio_interrupt_clear(pio2, 6);
        pio_interrupt_clear(pio2, 7);
        pio_interrupt_clear(pio2, 1);
        g_last_priority_response = 0;
    }
    pio_interrupt_clear(pio1, 1);
    pio_interrupt_clear(pio2, 0);
    if (!keep_reset) {
        pio_interrupt_clear(pio1, 2);
        g_reset_pending.store(false, std::memory_order_release);
    }

    gpio_set_dir_masked64(SNES_DATA_MASK, 0);
    for (uint pin = SNES_DATA_RAW_BASE; pin < SNES_DATA_RAW_BASE + SNES_DATA_RAW_COUNT; ++pin)
        gpio_set_function(pin, GPIO_FUNC_SIO);
    snes_local_control_sio(control_word);
    critical_section_exit(&g_pio_gate);
}

void snes_pio_pause() {
    // Console-side ROM access retains translated reset and bus observations.
    snes_pio_isolate(SNES_CONTROL_BUS_ISOLATED, true);
}

void snes_pio_stop() {
    // Standalone entry must never enable /C_OE, including when PIO has
    // just been initialized and the local NOR reset pin is already driven.
    snes_pio_isolate(SNES_CONTROL_STANDALONE, false);
}

static bool snes_init_sms() {
    if (NOR_ONLY)
        return pio_sm_init(pio0, g_control_sm, g_control_offset, &g_control_config) >= 0 &&
               pio_sm_init(pio0, g_nor_ce_sm, g_nor_ce_offset, &g_nor_ce_config) >= 0 &&
               pio_sm_init(pio0, g_nor_data_oe_sm, g_control_offset, &g_nor_data_oe_config) >= 0 &&
               pio_sm_init(pio1, g_reset_sm, g_reset_offset, &g_reset_config) >= 0 &&
               pio_sm_init(pio2, g_nor_select_sm, g_nor_select_offset, &g_nor_select_config) >= 0 &&
               pio_sm_init(pio2, g_read_sm, g_read_offset, &g_read_config) >= 0;
    if (g_priority && (
        pio_sm_init(pio0, g_nor_ce_sm, g_nor_ce_offset, &g_nor_ce_config) < 0 ||
        pio_sm_init(pio0, g_nor_data_oe_sm, g_priority_data_offset, &g_nor_data_oe_config) < 0 ||
        pio_sm_init(pio1, g_nor_select_sm, g_nor_select_offset, &g_nor_select_config) < 0 ||
        pio_sm_init(pio2, g_route_sm, g_route_offset, &g_route_config) < 0))
        return false;
    return pio_sm_init(pio0, g_control_sm, g_control_offset, &g_control_config) >= 0 &&
           pio_sm_init(pio0, g_write_address_sm, g_write_address_offset, &g_write_address_config) >= 0 &&
           pio_sm_init(pio1, g_write_trigger_sm, g_write_trigger_offset, &g_write_trigger_config) >= 0 &&
           pio_sm_init(pio1, g_write_capture_sm, g_write_capture_offset, &g_write_capture_config) >= 0 &&
           pio_sm_init(pio1, g_reset_sm, g_reset_offset, &g_reset_config) >= 0 &&
           pio_sm_init(pio2, g_read_sm, g_read_offset, &g_read_config) >= 0;
}

bool snes_pio_try_resume() {
    if (!g_pio_started.load(std::memory_order_acquire))
        return false;

    critical_section_enter_blocking(&g_pio_gate);
    if (!g_pio_paused.load(std::memory_order_acquire)) {
        critical_section_exit(&g_pio_gate);
        return true;
    }

    pio_interrupt_clear(pio1, 1);
    pio_interrupt_clear(pio1, 2);
    pio_interrupt_clear(pio2, 0);

    if (!snes_init_sms()) {
        critical_section_exit(&g_pio_gate);
        return false;
    }

    if (NOR_ONLY) {
        pio_interrupt_clear(pio2, 4);
        pio_interrupt_clear(pio2, 5);
        snes_local_control_sio(SNES_CONTROL_NOR_IDLE);
        constexpr uint64_t controls = (1ULL << SNES_ROM_CE_N_PIN) |
                                      (1ULL << SNES_ROM_RD_N_PIN) |
                                      (1ULL << SNES_DATA_OE_N_PIN);
        pio_sm_set_pins_with_mask64(pio0, g_control_sm, controls, controls);
        pio_sm_set_pindirs_with_mask64(pio0, g_control_sm, controls, controls);
        gpio_set_dir_masked64(SNES_DATA_MASK, 0);
        pio_gpio_init(pio0, SNES_ROM_CE_N_PIN);
        pio_gpio_init(pio0, SNES_ROM_RD_N_PIN);
        pio_gpio_init(pio0, SNES_DATA_OE_N_PIN);
        pio_sm_set_enabled(pio0, g_nor_ce_sm, true);
        pio_sm_set_enabled(pio0, g_nor_data_oe_sm, true);
        pio_sm_set_enabled(pio0, g_control_sm, true);
        pio_sm_set_enabled(pio1, g_reset_sm, true);
        pio_sm_set_enabled(pio2, g_nor_select_sm, true);
        pio_sm_set_enabled(pio2, g_read_sm, true);
        g_pio_paused.store(false, std::memory_order_release);
        critical_section_exit(&g_pio_gate);
        return true;
    }

    snes_start_dma();

    if (g_priority) {
        pio_interrupt_clear(pio1, 4);
        pio_interrupt_clear(pio2, 1);
        pio_interrupt_clear(pio2, 5);
        pio_interrupt_clear(pio2, 6);
        pio_interrupt_clear(pio2, 7);
        g_last_priority_response = 0;
        snes_local_control_sio(SNES_CONTROL_CONSOLE_IDLE);
        constexpr uint64_t ce = 1ULL << SNES_ROM_CE_N_PIN;
        constexpr uint64_t oe = 1ULL << SNES_ROM_RD_N_PIN;
        constexpr uint64_t data = (1ULL << SNES_DATA_DIR_PIN) | (1ULL << SNES_DATA_OE_N_PIN);
        pio_sm_set_pins_with_mask64(pio0, g_control_sm, oe, oe);
        pio_sm_set_pindirs_with_mask64(pio0, g_control_sm, oe, oe);
        pio_sm_set_pins_with_mask64(pio0, g_nor_ce_sm, ce, ce);
        pio_sm_set_pindirs_with_mask64(pio0, g_nor_ce_sm, ce, ce);
        pio_sm_set_pins_with_mask64(pio0, g_nor_data_oe_sm, 0, data);
        pio_sm_set_pindirs_with_mask64(pio0, g_nor_data_oe_sm, data, data);
        pio_sm_set_pindirs_with_mask64(pio2, g_read_sm, 0, SNES_DATA_MASK);
        pio_gpio_init(pio0, SNES_ROM_RD_N_PIN);
        pio_gpio_init(pio0, SNES_ROM_CE_N_PIN);
        pio_gpio_init(pio0, SNES_DATA_DIR_PIN);
        pio_gpio_init(pio0, SNES_DATA_OE_N_PIN);
        for (uint pin = SNES_DATA_RAW_BASE; pin < SNES_DATA_RAW_BASE + SNES_DATA_RAW_COUNT; ++pin)
            pio_gpio_init(pio2, pin);
        pio_sm_set_enabled(pio0, g_nor_ce_sm, true);
        pio_sm_set_enabled(pio0, g_nor_data_oe_sm, true);
        pio_sm_set_enabled(pio1, g_nor_select_sm, true);
        pio_sm_set_enabled(pio2, g_route_sm, true);
    } else {
        const uint8_t idle_word = SNES_CONTROL_CONSOLE_IDLE;
        pio_sm_set_pins_with_mask64(
            pio0, g_control_sm,
            static_cast<uint64_t>(idle_word) << SNES_LOCAL_CONTROL_BASE,
            SNES_LOCAL_CONTROL_MASK
        );
        pio_sm_set_pindirs_with_mask64(
            pio0, g_control_sm, SNES_LOCAL_CONTROL_MASK, SNES_LOCAL_CONTROL_MASK
        );
        pio_sm_set_pindirs_with_mask64(pio2, g_read_sm, 0, SNES_DATA_MASK);

        for (uint pin = SNES_LOCAL_CONTROL_BASE;
             pin < SNES_LOCAL_CONTROL_BASE + SNES_LOCAL_CONTROL_COUNT; ++pin) {
            pio_gpio_init(pio0, pin);
        }
        for (uint pin = SNES_DATA_RAW_BASE; pin < SNES_DATA_RAW_BASE + SNES_DATA_RAW_COUNT; ++pin)
            pio_gpio_init(pio2, pin);

        pio_sm_exec(pio2, g_read_sm, pio_encode_set(pio_x, SNES_CONTROL_CONSOLE_IDLE));
    }

    pio_sm_set_enabled(pio0, g_control_sm, true);
    pio_sm_set_enabled(pio0, g_write_address_sm, true);
    pio_sm_set_enabled(pio1, g_write_trigger_sm, true);
    pio_sm_set_enabled(pio1, g_write_capture_sm, true);
    pio_sm_set_enabled(pio1, g_reset_sm, true);
    pio_sm_set_enabled(pio2, g_read_sm, true);

    g_pio_paused.store(false, std::memory_order_release);
    critical_section_exit(&g_pio_gate);
    return true;
}

void snes_pio_resume() {
    if (g_pio_started.load(std::memory_order_acquire) && !snes_pio_try_resume())
        panic("Unable to initialize PIO state machine");
}

const char* snes_pio_start(SuperFx& fx) {
    g_fx = &fx;
    snes_init_fast_tables();
    g_priority = !NOR_ONLY && fx.config().chip == FxChip::FX3 &&
                 !fx.config().fx3_completion_irq && g_ram_size &&
                 (g_rom_map == SnesRomMap::Fx3 || g_rom_map == SnesRomMap::Fx3Physical);
    critical_section_init(&g_pio_gate);
    g_pio_started.store(false, std::memory_order_relaxed);
    g_pio_paused.store(true, std::memory_order_relaxed);
    g_reset_pending.store(false, std::memory_order_relaxed);
    g_queue_fault.store(false, std::memory_order_relaxed);
    g_read_deadline_fault.store(false, std::memory_order_relaxed);
    g_write_pending = false;

    if (pio_set_gpio_base(pio0, SNES_PIO_LOWER_BASE) < 0 ||
        pio_set_gpio_base(pio1, SNES_PIO_UPPER_BASE) < 0 ||
        pio_set_gpio_base(pio2, SNES_PIO_UPPER_BASE) < 0) {
        return "Unable to configure RP2350B PIO GPIO windows";
    }

    // No transaction waits on the fabric or either core in NOR-only mode.
    if (NOR_ONLY) {
        if (!snes_claim_sm(pio0, g_control_sm) ||
            !snes_claim_sm(pio0, g_nor_ce_sm) ||
            !snes_claim_sm(pio0, g_nor_data_oe_sm) ||
            !snes_claim_sm(pio1, g_reset_sm) ||
            !snes_claim_sm(pio2, g_read_sm) ||
            !snes_claim_sm(pio2, g_nor_select_sm))
            return "Unable to claim NOR-only PIO state machine";

        if (!snes_add_program(pio0, &snes_nor_output_program, g_control_offset) ||
            !snes_add_program(pio0, &snes_nor_ce_program, g_nor_ce_offset) ||
            !snes_add_program(pio1, &snes_reset_program, g_reset_offset) ||
            !snes_add_program(pio2, &snes_nor_read_program, g_read_offset) ||
            !snes_add_program(pio2, &snes_nor_select_program, g_nor_select_offset))
            return "Unable to load NOR-only PIO program";

        g_control_config = snes_nor_output_program_get_default_config(g_control_offset);
        g_nor_ce_config = snes_nor_ce_program_get_default_config(g_nor_ce_offset);
        g_nor_data_oe_config = g_control_config;
        g_reset_config = snes_reset_program_get_default_config(g_reset_offset);
        g_read_config = snes_nor_read_program_get_default_config(g_read_offset);
        g_nor_select_config = snes_nor_select_program_get_default_config(g_nor_select_offset);

        sm_config_set_out_pins(&g_control_config, SNES_ROM_RD_N_PIN, 1);
        sm_config_set_out_pins(&g_nor_ce_config, SNES_ROM_CE_N_PIN, 1);
        sm_config_set_out_pins(&g_nor_data_oe_config, SNES_DATA_OE_N_PIN, 1);
        sm_config_set_in_pins(&g_read_config, SNES_I_CART_N_PIN);
        if (!snes_init_sms())
            return "Unable to initialize NOR-only PIO state machine";
    } else {
        // No state machine, DMA or IRQ is enabled until all resources are valid.
        // On failure leave everything isolated; the fault path does not retry startup.
        if (!snes_claim_sm(pio0, g_control_sm) ||
            !snes_claim_sm(pio0, g_write_address_sm) ||
            !snes_claim_sm(pio1, g_write_trigger_sm) ||
            !snes_claim_sm(pio1, g_write_capture_sm) ||
            !snes_claim_sm(pio1, g_reset_sm) ||
            !snes_claim_sm(pio2, g_read_sm))
            return "Unable to claim SNES PIO state machine";

        if (g_priority && (!snes_claim_sm(pio0, g_nor_ce_sm) ||
                           !snes_claim_sm(pio0, g_nor_data_oe_sm) ||
                           !snes_claim_sm(pio1, g_nor_select_sm) ||
                           !snes_claim_sm(pio2, g_route_sm)))
            return "Unable to claim priority bus state machines";

        if (g_priority && (
            !snes_add_program(pio0, &snes_priority_ce_program, g_nor_ce_offset) ||
            !snes_add_program(pio0, &snes_priority_data_program, g_priority_data_offset) ||
            !snes_add_program(pio1, &snes_priority_select_program, g_nor_select_offset) ||
            !snes_add_program(pio2, &snes_priority_route_program, g_route_offset)))
            return "Unable to load priority bus programs";

        if (!snes_add_program(pio0, g_priority ? &snes_nor_output_program : &snes_control_output_program, g_control_offset) ||
            !snes_add_program(pio0, &snes_write_address_program, g_write_address_offset) ||
            !snes_add_program(pio1, &snes_write_trigger_program, g_write_trigger_offset) ||
            !snes_add_program(pio1, &snes_write_capture_program, g_write_capture_offset) ||
            !snes_add_program(pio1, &snes_reset_program, g_reset_offset) ||
            !snes_add_program(pio2, g_priority ? &snes_priority_read_program : &snes_read_program, g_read_offset))
            return "Unable to load SNES PIO program";

        g_control_config = snes_control_output_program_get_default_config(g_control_offset);
        g_write_address_config = snes_write_address_program_get_default_config(g_write_address_offset);
        g_write_trigger_config = snes_write_trigger_program_get_default_config(g_write_trigger_offset);
        g_write_capture_config = snes_write_capture_program_get_default_config(g_write_capture_offset);
        g_reset_config = snes_reset_program_get_default_config(g_reset_offset);
        g_read_config = g_priority ? snes_priority_read_program_get_default_config(g_read_offset)
                                  : snes_read_program_get_default_config(g_read_offset);

        if (g_priority) {
            g_control_config = snes_nor_output_program_get_default_config(g_control_offset);
            g_nor_ce_config = snes_priority_ce_program_get_default_config(g_nor_ce_offset);
            g_nor_data_oe_config = snes_priority_data_program_get_default_config(g_priority_data_offset);
            g_nor_select_config = snes_priority_select_program_get_default_config(g_nor_select_offset);
            sm_config_set_out_pins(&g_control_config, SNES_ROM_RD_N_PIN, 1);
            sm_config_set_out_pins(&g_nor_ce_config, SNES_ROM_CE_N_PIN, 1);
            sm_config_set_set_pins(&g_nor_data_oe_config, SNES_DATA_DIR_PIN, 2);
            sm_config_set_in_pins(&g_nor_select_config, SNES_I_CART_N_PIN);
            sm_config_set_jmp_pin(&g_nor_select_config, SNES_I_SRAM_SEL_N_PIN);
            g_route_config = snes_priority_route_program_get_default_config(g_route_offset);
            sm_config_set_in_pins(&g_route_config, SNES_I_CART_N_PIN);
        } else {
            sm_config_set_out_pins(&g_control_config, SNES_LOCAL_CONTROL_BASE, SNES_LOCAL_CONTROL_COUNT);
        }
        sm_config_set_out_shift(&g_control_config, true, false, 32);

        sm_config_set_in_pins(&g_write_address_config, SNES_ADDR_RAW_BASE);
        sm_config_set_in_shift(&g_write_address_config, false, false, 32);

        sm_config_set_in_pins(&g_write_capture_config, SNES_DATA_RAW_BASE);
        sm_config_set_jmp_pin(&g_write_capture_config, SNES_I_WR_N_PIN);
        sm_config_set_in_shift(&g_write_capture_config, false, false, 32);
        sm_config_set_out_shift(&g_write_capture_config, true, false, 32);

        if (g_priority)
            sm_config_set_jmp_pin(&g_read_config, SNES_I_RD_N_PIN);
        else
            sm_config_set_jmp_pin(&g_read_config, SNES_I_CART_N_PIN);
        sm_config_set_out_pins(&g_read_config, SNES_DATA_RAW_BASE, SNES_DATA_RAW_COUNT);
        sm_config_set_in_shift(&g_read_config, false, false, 32);
        sm_config_set_out_shift(&g_read_config, true, false, 32);

        if (!snes_init_sms())
            return "Unable to initialize PIO state machine";

        if ((!g_priority && !snes_claim_dma(g_read_control_dma)) ||
            !snes_claim_dma(g_write_trigger_dma) ||
            !snes_claim_dma(g_write_address_dma))
            return "Unable to claim SNES bus DMA channel";
        if (!g_priority) g_read_control_dma_config = snes_dma_config(
            g_read_control_dma, pio_get_dreq(pio2, g_read_sm, false)
        );
        g_write_trigger_dma_config = snes_dma_config(
            g_write_trigger_dma, pio_get_dreq(pio1, g_write_trigger_sm, false)
        );
        g_write_address_dma_config = snes_dma_config(
            g_write_address_dma, pio_get_dreq(pio0, g_write_address_sm, false)
        );

    }

    pio_interrupt_clear(pio1, 1);
    pio_interrupt_clear(pio1, 2);
    pio_interrupt_clear(pio2, 0);
    pio_set_irq0_source_enabled(pio1, pis_interrupt1, !NOR_ONLY);
    pio_set_irq0_source_enabled(pio1, pis_interrupt2, true);
    pio_set_irq0_source_enabled(pio2, pis_interrupt0, !NOR_ONLY);
    pio_set_irq0_source_enabled(pio2, pis_interrupt1, g_priority);

    const uint pio1_irq = pio_get_irq_num(pio1, 0);
    const uint pio2_irq = pio_get_irq_num(pio2, 0);
    irq_set_exclusive_handler(pio1_irq, snes_control_irq_handler);
    irq_set_exclusive_handler(pio2_irq, snes_read_irq_handler);
    if (g_priority) {
        // Preserve write-before-read ordering at equal bus IRQ priority.
        irq_set_priority(pio1_irq, 0);
        irq_set_priority(pio2_irq, 0);
    }
    irq_set_enabled(pio1_irq, true);
    irq_set_enabled(pio2_irq, !NOR_ONLY);

    g_pio_started.store(true, std::memory_order_release);
    return nullptr;
}

bool snes_pio_reset_pending() {
    return g_reset_pending.load(std::memory_order_acquire);
}

bool __not_in_flash_func(snes_pio_service_reset)() {
    const uint32_t irq_state = save_and_disable_interrupts();
    bool accepted = true;
    if (g_reset_pending.load(std::memory_order_acquire)) {
        accepted = fx_sync_reset();
        if (accepted) {
            fx3_audio_request_reset();
            fx3_video_request_reset();
            g_reset_pending.store(false, std::memory_order_release);
        }
    }
    restore_interrupts(irq_state);
    return accepted;
}
