/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <stdint.h>

namespace fx_timing {

constexpr uint32_t NTSC_MASTER_HZ = 21477272u;
constexpr uint32_t PAL_MASTER_HZ = 21281370u;
constexpr uint32_t MAX_CATCHUP_US = 100u;

/// Baseline cached instruction latency in SNES master-clock ticks.
/// Fetches, cache misses, RAM/ROM waits and multiplier delays already charged by step() are not added twice.
constexpr uint32_t minimum_ticks(uint8_t opcode, bool fast_clock, bool fast_multiply,
                                 bool alt1 = false, bool alt2 = false) {
    const uint32_t fetch = fast_clock ? 1u : 2u;
    const uint8_t family = opcode >> 4;
    uint32_t cycles = 1;
    // Prefix instructions have already retired, so only charge the current opcode.
    if ((opcode >= 0x05u && opcode <= 0x0Fu) || family == 0xAu)
        cycles = 2;
    else if (family == 0xFu)
        cycles = 3;

    // The original manuals give cache execution ranges for buffered memory operations.
    // Use their lower bounds; existing pipeline waits can increase the elapsed time.
    if (opcode >= 0x40u && opcode <= 0x4Bu)
        cycles = alt1 ? 5u : 7u;
    else if (opcode == 0x4Cu && alt1)
        cycles = 19u;
    else if (family == 0xAu && alt1)
        cycles = 9u;
    else if (family == 0xFu && alt1)
        cycles = 10u;
    else if (family == 0xAu && alt2)
        cycles = 2u;
    else if (family == 0xFu && alt2)
        cycles = 3u;

    uint32_t ticks = fetch * cycles;
    if (family == 8u)
        ticks += fast_multiply ? 1u : 2u;
    else if (opcode == 0x9Fu)
        ticks += (fast_multiply ? 3u : 7u) * fetch;
    return ticks;
}

} // namespace fx_timing
