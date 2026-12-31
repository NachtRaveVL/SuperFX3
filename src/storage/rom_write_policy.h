/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#ifndef SUPERFX3_ROM_WRITE_PROTECTED
#define SUPERFX3_ROM_WRITE_PROTECTED 0
#endif

/// Mirrors the board's write-protect policy when the NOR-only JR1 net cannot be sampled.
constexpr bool rom_writes_allowed() { return !SUPERFX3_ROM_WRITE_PROTECTED; }
