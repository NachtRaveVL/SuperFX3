/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

/// Initializes USB without connecting the disk. False if USB itself cannot start.
bool usb_rom_loader_init();
/// Latches a fatal startup failure before the normal loader has been enabled.
/// The diagnostic volume never probes or programs either flash; reset to retry.
void usb_rom_loader_set_startup_fault(const char* stage, const char* reason);
/// Latches a fatal runtime fault and removes programming access.
void usb_rom_loader_set_runtime_fault(const char* stage, const char* reason);
/// Connects MSC only while the console bus is isolated.
void usb_rom_loader_set_enabled(bool enabled);
/// Services TinyUSB and deferred installation outside MSC callbacks.
void usb_rom_loader_task();
