/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <stdint.h>

/// Nonblocking ownership prevents cross-core flash lockout deadlocks.
bool qspi_bus_try_acquire();
/// Returns shared QSPI ownership after XIP is restored.
void qspi_bus_release();

/// Requests an SRAM-only bus window before accessing SD.
bool qspi_bus_audio_begin();
/// Returns live bus service to its normal XIP-safe mode.
void qspi_bus_audio_end();
/// Acknowledges SD handoffs at safe cartridge-bus boundaries.
void qspi_bus_core0_service();
/// Requests cancellation so reset or queued writes are not delayed.
void qspi_bus_audio_cancel();
/// Lets SD transactions terminate cooperatively.
bool qspi_bus_audio_cancelled();
