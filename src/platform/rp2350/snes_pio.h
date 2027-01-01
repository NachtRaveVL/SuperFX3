/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <atomic>

#include "../../fx/fx_core.h"
#include "../../storage/snes_rom_layout.h"

/// Binds the shared atomic SRAM for direct native reads while the bus is disconnected.
void snes_pio_bind_ram(std::atomic<uint8_t>* ram, uint32_t capacity);

/// Selects the installed ROM's SRAM windows while the bus is disconnected.
void snes_pio_set_rom_map(SnesRomMap map, uint32_t ram_size = 128u * 1024u);

/// Starts the PIO state machines that monitor SNES bus transactions.
/// Returns a static error reason on failure, nullptr on success; PIO stays paused.
const char* snes_pio_start(SuperFx& fx);
/// Temporarily disconnects PIO control of the cartridge bus.
void snes_pio_pause();
/// Stops all PIO bus watchers before entering console-disconnected mode.
void snes_pio_stop();
/// Restores PIO control after a GSU-side physical ROM access.
void snes_pio_resume();
/// Non-panicking resume for startup before normal bus service is enabled.
bool snes_pio_try_resume();
/// Records a new GSU ROM ownership state and applies it immediately when /RD is idle.
void snes_pio_request_rom_ownership(bool blocked);
/// Applies any deferred GSU ROM ownership change at a safe /RD-high point.
void snes_pio_sync_rom_ownership();
/// Returns true when the PIO reset watcher has observed /RESET asserted.
bool snes_pio_reset_pending();
/// Polls the native bus before background work; matching older SRAM writes stay visible.
void snes_pio_priority_poll();
/// Detects command loss so execution cannot continue with stale state.
bool snes_pio_queue_fault();
/// Reports a missed response deadline so the bus can isolate rather than return stale data.
bool snes_pio_read_deadline_fault();
/// Applies or queues a pending reset before later CPU writes; false requests a retry.
bool snes_pio_service_reset();

/// Switches live interrupt roots to SRAM before XIP is disabled.
bool snes_pio_sd_begin();
/// Restores ordinary interrupt roots only after XIP resumes.
void snes_pio_sd_end();
