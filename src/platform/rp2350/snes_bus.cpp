/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#include <atomic>

#include "snes_bus.h"
#include "snes_bus_layout.h"
#include "snes_pio.h"
#include "fx_sync.h"
#include "audio/fx3_audio_stream.h"
#include "video/fx3_video_stream.h"

#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "pico.h"
#include "pico/stdlib.h"
#include "pico/sync.h"
#include "pico/time.h"

#ifndef SNES_FX3
#error "This firmware requires PICO_BOARD=snes_fx3"
#endif

static std::atomic<bool> g_bus_request {false};
static std::atomic<bool> g_bus_granted {false};
static SuperFx* g_fx = nullptr;
static uint32_t g_rom_access_cycles = 0;
static uint32_t g_rom_address_setup_cycles = 0;
static uint32_t g_rom_address_hold_cycles = 0;
static bool g_started = false;
/// Exclusive bus ownership phases across console power transitions.
enum class BusMode : uint8_t { Isolated, Standalone, Console, Transition, Fault };
static std::atomic<BusMode> g_mode {BusMode::Isolated};
static bool g_isolated = true;
static bool g_console_allowed = true;
static bool g_transition_prepared = false;
static bool g_reset_queued = false;
static bool g_presence_sample = false;
static uint64_t g_presence_since_us = 0;
static const char* g_fault_reason = nullptr;
static constexpr uint32_t PRESENCE_SETTLE_US = 5000;
static constexpr uint32_t TRANSITION_TIMEOUT_US = 250000;
static critical_section_t g_irq_gate;
static bool g_core_irq = false;
static bool g_busy_irq = false;

static SnesNorResetTiming g_nor_reset{};
static uint32_t g_reset_cycles_per_us = 1;
// S29GL064S: 1 us local reset pulse; assertion-to-access guards.
static constexpr uint32_t NOR_RESET_GUARD_US = 50;
static constexpr uint32_t NOR_USB_RESET_GUARD_US = 1000;

static void snes_local_control(uint8_t word) {
    gpio_put_masked64(
        SNES_LOCAL_CONTROL_MASK,
        static_cast<uint64_t>(word) << SNES_LOCAL_CONTROL_BASE
    );
    gpio_set_dir_masked64(SNES_LOCAL_CONTROL_MASK, SNES_LOCAL_CONTROL_MASK);
    for (uint pin = SNES_LOCAL_CONTROL_BASE;
         pin < SNES_LOCAL_CONTROL_BASE + SNES_LOCAL_CONTROL_COUNT; ++pin) {
        gpio_set_function(pin, GPIO_FUNC_SIO);
    }
}

static bool __not_in_flash_func(snes_console_detected)() {
    return gpio_get(SNES_PRES_PIN) == SNES_PRES_ACTIVE_LEVEL;
}

// /I_RST shares the NOR RESET# net. With /C_OE disabled, drive it
// directly; /O_RST only drives the console-side open-drain buffer.
static void snes_take_local_reset() {
    gpio_set_dir_masked64(SNES_I_CONTROL_MASK, 0);
    // Allow the control translator outputs to reach high impedance before
    // taking ownership of its reset output. This is not part of the pulse.
    busy_wait_at_least_cycles(g_reset_cycles_per_us);
    gpio_put(SNES_I_RESET_N_PIN, 0);
    gpio_set_dir(SNES_I_RESET_N_PIN, GPIO_OUT);
    g_nor_reset.asserted_us = time_us_64();
    // At least 1 us.
    busy_wait_at_least_cycles(g_reset_cycles_per_us);
}

static void snes_release_local_reset() {
    gpio_put(SNES_I_RESET_N_PIN, 1);
}

static void snes_finish_local_reset(uint32_t guard_us) {
    snes_release_local_reset();
    g_nor_reset.released_us = time_us_64();
    g_nor_reset.guard_us = guard_us;

    // Include timer quantization and elapsed assertion time.
    uint64_t deadline = g_nor_reset.asserted_us + guard_us + 1u;
    const uint64_t release_deadline = g_nor_reset.released_us + 2u;
    if (deadline < release_deadline)
        deadline = release_deadline;
    // tVCS/tVIOS are 50 us; the MCU timer is only a proxy for supply age.
    if (deadline < NOR_RESET_GUARD_US + 1u)
        deadline = NOR_RESET_GUARD_US + 1u;
    const uint64_t now = time_us_64();
    g_nor_reset.wait_us = now < deadline ? static_cast<uint32_t>(deadline - now) : 0u;
    if (g_nor_reset.wait_us)
        busy_wait_at_least_cycles(g_nor_reset.wait_us * g_reset_cycles_per_us);
    g_nor_reset.ready_us = time_us_64();
}

SnesNorResetTiming snes_bus_nor_reset_timing() { return g_nor_reset; }

static void snes_release_local_reset_to_console() {
    gpio_set_dir_masked64(SNES_I_CONTROL_MASK, 0);
}

static void snes_bus_fail(const char* reason) {
    snes_pio_stop();
    snes_local_control(SNES_CONTROL_STANDALONE);
    gpio_set_dir_masked64(SNES_ADDR_MASK | SNES_DATA_MASK | SNES_I_CONTROL_MASK, 0);
    gpio_put(SNES_O_RESET_N_PIN, 0);
    g_isolated = true;
    g_started = false;
    g_fault_reason = reason;
    g_mode.store(BusMode::Fault, std::memory_order_release);
}

const char* snes_bus_fault_reason() { return g_fault_reason; }
void snes_bus_set_console_allowed(bool allowed) { g_console_allowed = allowed; }

static void snes_begin_transition(bool present) {
    gpio_put(SNES_O_RESET_N_PIN, 0);
    g_mode.store(BusMode::Transition, std::memory_order_release);
    g_transition_prepared = false;
    g_reset_queued = false;
    g_presence_sample = present;
    g_presence_since_us = time_us_64();
}

void snes_bus_poll_presence() {
    if (!g_started)
        return;
    const bool present = snes_console_detected();
    const BusMode mode = g_mode.load(std::memory_order_acquire);
    if ((mode == BusMode::Console && !present) ||
        (mode == BusMode::Standalone && present)) {
        snes_begin_transition(present);
    } else if (mode == BusMode::Transition && present != g_presence_sample) {
        g_presence_sample = present;
        g_presence_since_us = time_us_64();
    }
}

static void snes_service_transition() {
    if (!g_transition_prepared) {
        // A granted legacy read owns the physical pins until it releases them.
        if (g_bus_granted.load(std::memory_order_acquire) &&
            g_bus_request.load(std::memory_order_acquire))
            return;
        g_bus_granted.store(false, std::memory_order_release);
        snes_pio_stop();
        gpio_set_dir_masked64(SNES_ADDR_MASK | SNES_DATA_MASK, 0);
        g_isolated = true;
        fx3_audio_request_reset();
        fx3_video_request_reset();
        g_transition_prepared = true;
    }
    if (!g_reset_queued)
        g_reset_queued = fx_sync_reset();
    const uint64_t elapsed_us = time_us_64() - g_presence_since_us;
    if (!g_reset_queued || !fx_sync_idle()) {
        if (elapsed_us >= TRANSITION_TIMEOUT_US)
            snes_bus_fail("SuperFX reset acknowledgement timed out");
        return;
    }
    if (elapsed_us < PRESENCE_SETTLE_US)
        return;

    if (g_presence_sample) {
        if (!g_console_allowed)
            return;
        snes_local_control(SNES_CONTROL_STANDALONE);
        snes_release_local_reset_to_console();
        if (!snes_pio_try_resume()) {
            snes_bus_fail("Unable to resume PIO state machines");
            return;
        }
        // /O_RST holds the console and, through U10, the NOR in reset.
        busy_wait_at_least_cycles(NOR_RESET_GUARD_US * g_reset_cycles_per_us);
        if (!snes_console_detected()) {
            snes_pio_stop();
            snes_begin_transition(false);
            return;
        }
        g_isolated = false;
        g_mode.store(BusMode::Console, std::memory_order_release);
        gpio_put(SNES_O_RESET_N_PIN, 1);
    } else {
        snes_local_control(SNES_CONTROL_STANDALONE);
        snes_take_local_reset();
        snes_finish_local_reset(NOR_USB_RESET_GUARD_US);
        if (snes_console_detected()) {
            snes_begin_transition(true);
            return;
        }
        g_mode.store(BusMode::Standalone, std::memory_order_release);
    }
}

// Returns true only when the translated console bus is between transactions.
static bool snes_bus_idle() {
    return gpio_get(SNES_I_RD_N_PIN) && gpio_get(SNES_I_WR_N_PIN) &&
           gpio_get(SNES_I_CART_N_PIN);
}

void snes_bus_init() {
    g_nor_reset = {};
    g_nor_reset.bus_init_us = time_us_64();
    const uint32_t sys_hz = clock_get_hz(clk_sys);
    g_reset_cycles_per_us = (sys_hz + 999999u) / 1000000u;
    critical_section_init(&g_irq_gate);
    g_core_irq = false;
    g_busy_irq = false;
    g_bus_request.store(false, std::memory_order_relaxed);
    g_bus_granted.store(false, std::memory_order_relaxed);
    g_started = false;
    g_mode.store(BusMode::Isolated, std::memory_order_relaxed);
    g_isolated = true;
    g_console_allowed = true;
    g_fault_reason = nullptr;

    gpio_init(SNES_PRES_PIN);
    gpio_set_dir(SNES_PRES_PIN, GPIO_IN);
    gpio_disable_pulls(SNES_PRES_PIN);
    gpio_init(SNES_SD_CS_N_PIN);
    gpio_put(SNES_SD_CS_N_PIN, 1);
    gpio_set_dir(SNES_SD_CS_N_PIN, GPIO_OUT);

    for (uint pin = SNES_ADDR_RAW_BASE;
         pin < SNES_ADDR_RAW_BASE + SNES_ADDR_RAW_COUNT; ++pin) {
        gpio_init(pin);
        gpio_disable_pulls(pin);
        gpio_set_dir(pin, GPIO_IN);
    }
    for (uint pin = SNES_DATA_RAW_BASE;
         pin < SNES_DATA_RAW_BASE + SNES_DATA_RAW_COUNT; ++pin) {
        gpio_init(pin);
        gpio_disable_pulls(pin);
        gpio_set_dir(pin, GPIO_IN);
    }
    // Weak pull-ups keep active-low controls idle while their translator is disabled.
    for (uint pin = SNES_I_CONTROL_BASE; pin <= SNES_I_SRAM_SEL_N_PIN; ++pin) {
        gpio_init(pin);
        gpio_set_dir(pin, GPIO_IN);
        gpio_pull_up(pin);
    }

    // Establish disabled ROM/transceiver strobes before any bus output is live.
    for (uint pin = SNES_LOCAL_CONTROL_BASE;
         pin < SNES_LOCAL_CONTROL_BASE + SNES_LOCAL_CONTROL_COUNT; ++pin) {
        gpio_init(pin);
        if (pin == SNES_ROM_RD_N_PIN || pin == SNES_ROM_WR_N_PIN ||
            pin == SNES_ROM_CE_N_PIN)
            gpio_pull_up(pin);
    }
    snes_local_control(SNES_CONTROL_STANDALONE);

    gpio_init(SNES_O_IRQ_N_PIN);
    gpio_put(SNES_O_IRQ_N_PIN, 1);
    gpio_set_dir(SNES_O_IRQ_N_PIN, GPIO_OUT);
    gpio_init(SNES_O_RESET_N_PIN);
    gpio_put(SNES_O_RESET_N_PIN, 0);
    gpio_set_dir(SNES_O_RESET_N_PIN, GPIO_OUT);

    // /C_OE is disabled: assert and release the NOR reset directly at
    // /I_RST. Keep /I_RD and /I_WR input-only.
    snes_take_local_reset();
    snes_finish_local_reset(NOR_RESET_GUARD_US);

    // Supported parallel ROMs have a worst-case 100 ns random-read time.
    g_rom_access_cycles = ((sys_hz + 9999999u) / 10000000u) + 2;
    g_rom_address_setup_cycles = ((sys_hz + 49999999u) / 50000000u) + 1;
    g_rom_address_hold_cycles = ((sys_hz + 99999999u) / 100000000u) + 1;
}

const char* snes_bus_start(SuperFx& fx) {
    g_fx = &fx;
    if (const char* error = snes_pio_start(fx))
        return error;
    g_started = true;
    snes_begin_transition(snes_console_detected());
    busy_wait_at_least_cycles(PRESENCE_SETTLE_US * g_reset_cycles_per_us);
    snes_bus_service();
    return g_fault_reason;
}

bool snes_bus_usb_mode() {
    return g_mode.load(std::memory_order_acquire) == BusMode::Standalone &&
           !snes_console_detected();
}

bool snes_bus_console_mode() {
    return g_mode.load(std::memory_order_acquire) == BusMode::Console &&
           snes_console_detected();
}

bool snes_bus_fault_usb_mode() {
    return !g_started && !snes_console_detected();
}

bool snes_bus_local_mode() { return g_isolated; }

bool snes_bus_begin_reset_save() {
    if (!snes_bus_console_mode() || gpio_get(SNES_I_RESET_N_PIN) ||
        g_bus_granted.load(std::memory_order_acquire) ||
        g_bus_request.load(std::memory_order_acquire))
        return false;
    gpio_put(SNES_O_RESET_N_PIN, 0);
    snes_pio_pause();
    return true;
}

void snes_bus_end_reset_save() {
    snes_bus_poll_presence();
    if (!snes_bus_console_mode())
        return;
    if (!snes_pio_try_resume()) {
        snes_bus_fail("Unable to resume PIO after save");
        return;
    }
    gpio_put(SNES_O_RESET_N_PIN, 1);
}

void __not_in_flash_func(snes_irq_write)(void* context, bool asserted) {
    (void)context;
    critical_section_enter_blocking(&g_irq_gate);
    g_core_irq = asserted;
    gpio_put(SNES_O_IRQ_N_PIN, (g_core_irq || g_busy_irq) ? 0 : 1);
    critical_section_exit(&g_irq_gate);
}

void snes_busy_irq_write(void*, bool asserted) {
    critical_section_enter_blocking(&g_irq_gate);
    g_busy_irq = asserted;
    gpio_put(SNES_O_IRQ_N_PIN, (g_core_irq || g_busy_irq) ? 0 : 1);
    critical_section_exit(&g_irq_gate);
}

uint8_t snes_rom_read(void* context, uint32_t address) {
    (void)context;

    // FX3 executes from the QSPI GSU-visible ROM and must never steal the parallel bus.
    if (!snes_bus_console_mode() || (g_fx && g_fx->config().chip == FxChip::FX3))
        return 0xFF;

    g_bus_request.store(true, std::memory_order_release);
    while (!g_bus_granted.load(std::memory_order_acquire)) {
        if (!snes_bus_console_mode() || !gpio_get(SNES_I_RESET_N_PIN)) {
            g_bus_request.store(false, std::memory_order_release);
            return 0xFF;
        }
        tight_loop_contents();
    }

    gpio_put_masked64(SNES_ADDR_MASK, snes_address_to_gpio(address));
    gpio_set_dir_masked64(SNES_ADDR_MASK, SNES_ADDR_MASK);

    busy_wait_at_least_cycles(g_rom_address_setup_cycles);
    snes_local_control(SNES_CONTROL_ROM_READ);
    busy_wait_at_least_cycles(g_rom_access_cycles);
    const uint8_t data = snes_data_from_gpio(gpio_get_all64());

    snes_local_control(SNES_CONTROL_BUS_ISOLATED);
    busy_wait_at_least_cycles(g_rom_address_hold_cycles);
    gpio_set_dir_masked64(SNES_ADDR_MASK, 0);

    g_bus_request.store(false, std::memory_order_release);
    while (g_bus_granted.load(std::memory_order_acquire))
        tight_loop_contents();
    return data;
}

void snes_bus_service() {
    if (!g_started)
        return;
    snes_bus_poll_presence();
    if (snes_pio_read_deadline_fault() && !g_bus_granted.load(std::memory_order_acquire)) {
        snes_bus_fail("SNES read response missed its bus cycle");
        return;
    }
    if (snes_pio_queue_fault() && !g_bus_granted.load(std::memory_order_acquire)) {
        snes_bus_fail("SuperFX command queue overflow");
        return;
    }
    const BusMode mode = g_mode.load(std::memory_order_acquire);
    if (mode == BusMode::Transition) {
        snes_service_transition();
        return;
    }
    if (mode != BusMode::Console)
        return;

    if (g_bus_granted.load(std::memory_order_acquire)) {
        if (g_bus_request.load(std::memory_order_acquire) ||
            (!snes_bus_idle() && gpio_get(SNES_I_RESET_N_PIN)))
            return;
        gpio_set_dir_masked64(SNES_ADDR_MASK, 0);
        if (!snes_pio_try_resume()) {
            g_bus_granted.store(false, std::memory_order_release);
            snes_bus_fail("Unable to resume PIO state machines");
            return;
        }
        g_bus_granted.store(false, std::memory_order_release);
        return;
    }

    if (snes_pio_reset_pending() &&
        !g_bus_request.load(std::memory_order_acquire) && snes_pio_service_reset()) {
        snes_irq_write(nullptr, false);
        snes_pio_sync_rom_ownership();
    }

    snes_pio_sync_rom_ownership();
    if (!g_bus_request.load(std::memory_order_acquire) || !snes_bus_idle())
        return;

    snes_pio_pause();
    if (!snes_bus_idle() || !snes_bus_console_mode()) {
        if (!snes_bus_console_mode()) {
            snes_bus_poll_presence();
            return;
        }
        if (!snes_pio_try_resume())
            snes_bus_fail("Unable to resume PIO state machines");
        return;
    }
    g_bus_granted.store(true, std::memory_order_release);
}
