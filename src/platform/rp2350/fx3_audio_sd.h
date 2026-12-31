/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include "audio/fx3_audio_stream.h"

// SD filesystem hooks use the bounded qspi_sd_command() shared-bus path.
// Defaults provide read-only FAT16/FAT32 access; missing cards fail safely.
/// Opens optional media lazily; absence does not fail cartridge startup.
extern "C" bool fx3_audio_sd_mount();
/// Selects a read-only audio asset on the mounted volume.
extern "C" bool fx3_audio_sd_open_file(const char* path);
/// Reads bounded bytes; negative results distinguish error and retry.
extern "C" int32_t fx3_audio_sd_read_file(uint8_t* data, uint32_t size);
/// Releases only the audio cursor, preserving the mounted volume.
extern "C" void fx3_audio_sd_close_file();

/// Returns the SD audio source; missing cards and files fail safely.
Fx3AudioSource fx3_audio_sd_source();
