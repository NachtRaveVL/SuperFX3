/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <atomic>
#include "audio/fx3_audio_stream.h"

/// Video playback phases visible to the SNES host.
enum class Fx3VideoStatus : uint8_t { Idle, Opening, Streaming, Eof, Error };
/// Video failure reasons exposed without disturbing cartridge execution.
enum class Fx3VideoError : uint8_t {
    None, Unavailable, Busy, OpenFailed, ReadFailed, InvalidFormat, BadCrc,
};

namespace fx3_video {
constexpr uint16_t MMIO_BASE = 0x7F40;
constexpr uint16_t MMIO_END = 0x7F5F;
constexpr uint32_t RAM_OFFSET = 0x10000; // Bank $71; bank $70 remains untouched.
constexpr uint32_t PAGE_SIZE = 0x8000;
constexpr uint32_t MAP_SIZE = 32u * 28u * 2u;
constexpr uint32_t PALETTE_SIZE = 32;
constexpr uint32_t MAX_TILES = 896;
constexpr uint8_t NO_PAGE = 0xFF;
/// Video MMIO offsets relative to the register window.
enum Register : uint8_t {
    Command, AssetIdLow, AssetIdHigh, Status, Error, Page, ActivePage, Flags,
    Pts = 0x08, TileBytes = 0x0C, FrameBytes = 0x0E,
    Duration = 0x10, FrameCount = 0x14, Version = 0x18,
    FrameDuration = 0x1C,
};
/// Host commands respecting active DMA ownership.
enum CommandValue : uint8_t { Stop, Play, Release };
}

/// Uses existing shared RAM and an exclusive GSU lock for DMA pages.
void fx3_video_init(const Fx3AudioSource& source, std::atomic<uint8_t>* ram,
                    bool (*acquire)(), void (*release)());
/// Services bounded frame reads and staged page publication on core 1.
void fx3_video_task();
/// Defers page cleanup to the owning core.
void fx3_video_request_reset();
/// Prevents guest execution from overwriting active video pages.
bool fx3_video_gsu_locked();
/// Identifies video controls before ordinary GSU decode.
bool fx3_video_mmio_address(uint32_t address);
/// Returns page and playback metadata without waiting on SD.
uint8_t fx3_video_host_read(uint16_t address);
/// Queues playback commands and acknowledges DMA ownership.
void fx3_video_host_write(uint16_t address, uint8_t value);
