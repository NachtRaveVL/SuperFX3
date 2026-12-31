/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <stdint.h>

/// Bounded transaction outcomes; callers can retry without hanging the bus.
enum class QspiSdResult : uint8_t { Ok, Unavailable, Busy, Cancelled, Timeout, ProtocolError };

/// Core 1 only; SRAM buffers and deasserted CS between calls preserve XIP safety.
/// Null TX clocks $FF; null RX discards input. select=false clocks an idle card.
/// clock_hz is a maximum in Hz.
QspiSdResult qspi_sd_exchange(const uint8_t* tx, uint8_t* rx, uint32_t size,
                             uint32_t clock_hz = 4000000u, bool select = true);

/// Keeps the command, response and optional data under one SD chip select.
/// block must include space for the payload plus two CRC bytes.
QspiSdResult qspi_sd_command(const uint8_t* command, uint8_t* response,
                            uint32_t response_size, uint8_t* block = nullptr,
                            uint32_t block_size = 0, uint32_t clock_hz = 4000000u);
