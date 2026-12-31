/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <stdint.h>

#include "../../fx/fx_core.h"

// Cartridge bus

/// Configures the fixed RP2350B cartridge pins in a safe listening state.
void snes_bus_init();
/// Starts the PIO front end after the SuperFX core and backend are initialized.
/// Returns a static error reason on startup failure, nullptr on success.
const char* snes_bus_start(SuperFx& fx);
/// Services reset, ROM ownership, and core-1 requests for exclusive physical bus access.
void snes_bus_service();
/// Observes power-mux status before any USB or console ownership change.
void snes_bus_poll_presence();
/// True only after confirmed console ownership and reset handoff.
bool snes_bus_console_mode();
/// Reports a latched bus failure for USB diagnostics.
const char* snes_bus_fault_reason();
/// Keeps the console in reset until ROM installation is complete.
void snes_bus_set_console_allowed(bool allowed);
/// Isolates the bus before a reset-triggered flash save.
bool snes_bus_begin_reset_save();
/// Restores normal bus service after the save finishes.
void snes_bus_end_reset_save();
/// True only while console presence is deasserted and the translated bus is isolated.
bool snes_bus_usb_mode();
/// Diagnostic-media access only, before PIO startup, with the console isolated.
bool snes_bus_fault_usb_mode();
/// True while translators isolate the console, including the boot-time ROM probe.
bool snes_bus_local_mode();

/// RP2350 timer timestamps (microseconds), not external NOR supply-rise timestamps.
struct SnesNorResetTiming {
    uint64_t bus_init_us;
    uint64_t asserted_us;
    uint64_t released_us;
    uint64_t ready_us;
    uint32_t guard_us;
    uint32_t wait_us;
};
/// Most recent locally generated NOR reset; passive console resets are unchanged.
SnesNorResetTiming snes_bus_nor_reset_timing();

/// Requests temporary physical-ROM bus ownership and reads one byte for legacy GSU1/2.
uint8_t snes_rom_read(void* context, uint32_t address);
/// Drives active-low /O_IRQ for GSU completion.
void snes_irq_write(void* context, bool asserted);
/// Standalone USB parallel-ROM busy owner only; QSPI saves never call this.
void snes_busy_irq_write(void* context, bool asserted);
