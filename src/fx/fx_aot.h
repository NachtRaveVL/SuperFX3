/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifndef SUPERFX3_AOT
#define SUPERFX3_AOT 0
#endif

/// Borrowed core state and callbacks; native code must preserve interpreter semantics.
typedef struct FxAotHost {
    void* context;
    uint16_t* r;
    uint16_t* ram_address;
    uint8_t* src_reg;
    uint8_t* dst_reg;
    uint8_t* program_bank;
    uint8_t* program_read_buffer;
    bool* zero;
    bool* carry;
    bool* sign;
    bool* overflow;
    bool* alt1;
    bool* alt2;
    bool* prefix;

    bool (*begin)(void*, uint8_t bank, uint16_t pc, uint8_t opcode);
    void (*finish)(void*);
    uint8_t (*operand)(void*);
    void (*write_reg)(void*, uint8_t reg, uint16_t value);
    uint8_t (*read_ram)(void*, uint16_t address);
    void (*write_ram)(void*, uint16_t address, uint8_t value);
    void (*service)(void*, unsigned operation, uint8_t argument);
    bool (*yield)(void*);
    bool* r15_changed;
} FxAotHost;

#define FX_AOT_ABI_VERSION 1u
#define FX_AOT_ROM_SIZE (3u * 1024u * 1024u)

/// ROM-identified native module accepted only when its ABI and identity match.
typedef struct FxAotModule {
    uint32_t abi_version;
    bool has_rom_identity;
    uint8_t rom_sha256[32];
    uint32_t (*run)(FxAotHost*, uint32_t budget);
} FxAotModule;

/// Interpreter operations retained as shared services for translated code.
enum FxAotService {
    FX_AOT_STOP, FX_AOT_CACHE, FX_AOT_PLOT_RPIX, FX_AOT_COLOR_CMODE,
    FX_AOT_MERGE, FX_AOT_JUMP, FX_AOT_GETC_RAMB_ROMB, FX_AOT_GETB,
    FX_AOT_MULT_DELAY, FX_AOT_FMULT_DELAY
};

#ifdef __cplusplus
/// Portable GSU execution core; platform access is isolated behind callbacks.
class SuperFx;
/// Borrows live interpreter state without copying registers or pipelines.
FxAotHost fx_aot_bind(SuperFx& core);
#endif
