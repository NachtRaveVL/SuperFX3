/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

/// Grants video exclusive RAM ownership only while the GSU is stopped.
bool fx_sync_video_acquire();
/// Returns framebuffer ownership to the GSU after host DMA stops.
void fx_sync_video_release();

#include <stdint.h>
#include <atomic>

#include "../../fx/fx_core.h"

/// Initializes cross-core SuperFX ownership, command queues, and runtime snapshots.
void fx_sync_init(SuperFx& fx, const FxBackend& backend);

/// Services queued CPU writes and executes a bounded SuperFX slice on core 1.
bool fx_sync_core1_service();

/// Provides a core-0-safe SNES register read using snapshots while core 1 owns state.
uint8_t fx_sync_cpu_read(uint16_t addr);
/// Reads native FX3 registers without waiting for shared GSU ownership.
uint8_t fx_sync_priority_cpu_read(uint16_t addr);
/// Applies or queues a native FX3 register write without taking the cross-core gate.
bool fx_sync_priority_cpu_write(uint16_t addr, uint8_t value);
/// Applies or queues a SNES register write according to current core ownership.
/// @return True when the write was applied or queued, or false when the command queue is full.
bool fx_sync_cpu_write(uint16_t addr, uint8_t value);

/// Provides a core-0-safe SNES RAM read while honoring the published ownership state.
uint8_t fx_sync_cpu_ram_read(uint32_t addr);
/// Provides a core-0-safe SNES RAM write while honoring the published ownership state.
void fx_sync_cpu_ram_write(uint32_t addr, uint8_t value);
/// Writes native shared SRAM directly without bypassing video ownership.
void fx_sync_priority_ram_write(uint32_t addr, uint8_t value, std::atomic<uint8_t>* ram);

/// Returns the latest synchronized SNES ROM ownership state.
bool fx_sync_rom_access_allowed();
/// Returns the latest synchronized SNES RAM ownership state.
bool fx_sync_ram_access_allowed();
/// Returns the blocked-ROM data pattern without taking the FxState lock.
uint8_t fx_sync_blocked_rom_value(uint32_t addr);

/// Resets immediately or queues reset for core 1 when it owns the SuperFX state.
/// @return True when reset was applied or successfully queued, or false when the command queue is full.
bool fx_sync_reset();
/// True when core 0 can safely own stopped processor state.
bool fx_sync_idle();

/// Transfers state ownership before the live SD window disables XIP.
bool fx_sync_sd_begin();
/// Serves registers without locking until Core 0 retires the SRAM-only SD IRQ roots.
uint8_t fx_sync_sd_cpu_read(uint16_t addr);
/// Queues CPU writes while core 1 cannot execute guest instructions.
bool fx_sync_sd_cpu_write(uint16_t addr, uint8_t value);
/// Serves shared RAM while the XIP bus belongs to SD.
uint8_t fx_sync_sd_ram_read(uint32_t addr);
/// Preserves active video pages during live SD service.
void fx_sync_sd_ram_write(uint32_t addr, uint8_t value);
/// Queues reset and cancels SD so reset cannot be lost during XIP suspension.
void fx_sync_sd_reset();
/// Applies deferred mutations after XIP returns, without running guest code.
void fx_sync_sd_drain_writes();
