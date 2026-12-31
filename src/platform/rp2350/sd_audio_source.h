/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <stdint.h>

/// Mounts optional read-only FAT media on demand.
bool sd_audio_mount();
/// Selects an audio asset without disturbing the video cursor.
bool sd_audio_open(const char* path);
/// Reads bounded bytes from the audio cursor.
int32_t sd_audio_read(uint8_t* data, uint32_t size);
/// Releases the audio cursor without unmounting shared media.
void sd_audio_close();

/// Selects a video asset without disturbing the audio cursor.
bool sd_video_open(const char* path);
/// Reuses the shared read-only FAT volume.
bool sd_video_mount();
/// Reads bounded bytes from the video cursor.
int32_t sd_video_read(uint8_t* data, uint32_t size);
/// Releases the video cursor without unmounting shared media.
void sd_video_close();
