/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#include "fx_aot.h"
#include "fx_core.h"

#include <cstring>

/// Controlled interpreter access for the translated execution ABI.
struct FxAotAccess {
    static SuperFx& core(void* context) { return *static_cast<SuperFx*>(context); }

    static bool begin(void* context, uint8_t bank, uint16_t pc, uint8_t opcode) {
        auto& fx = core(context);
        if (fx.config_.chip != FxChip::FX3 || fx.stopped_ ||
            bank > fx.config_.max_program_rom_bank ||
            fx.state_.program_bank != bank || fx.state_.r[15] != pc ||
            fx.state_.program_read_buffer != opcode)
            return false;
#if SUPERFX3_AOT
        if (!fx.aot_enabled()) return false;
#endif
        // Keep the existing fetch/cache timing and delayed RAM/ROM retirement.
        fx.read_opcode();
        return true;
    }

    static void finish(void* context) {
        auto& fx = core(context);
        if (fx.r15_changed_)
            fx.r15_changed_ = false;
        else
            fx.state_.r[15]++;
    }

    static uint8_t operand(void* context) { return core(context).read_operand(); }
    static void write_reg(void* context, uint8_t reg, uint16_t value) {
        core(context).write_reg(reg, value);
    }
    static uint8_t read_ram(void* context, uint16_t address) {
        return core(context).read_ram(address);
    }
    static void write_ram(void* context, uint16_t address, uint8_t value) {
        core(context).write_ram(address, value);
    }

    static void service(void* context, unsigned operation, uint8_t argument) {
        auto& fx = core(context);
        switch (operation) {
            case FX_AOT_STOP: fx.op_stop(); break;
            case FX_AOT_CACHE: fx.op_cache(); break;
            case FX_AOT_PLOT_RPIX: fx.op_plot_rpix(); break;
            case FX_AOT_COLOR_CMODE: fx.op_color_cmode(); break;
            case FX_AOT_MERGE: fx.op_merge(); fx.reset_prefix(); break;
            case FX_AOT_JUMP: fx.op_jmp(argument); break;
            case FX_AOT_GETC_RAMB_ROMB: fx.op_getc_ramb_romb(); break;
            case FX_AOT_GETB: fx.op_getb(); break;
            case FX_AOT_MULT_DELAY: fx.step(fx.state_.high_speed ? 1 : 2); break;
            case FX_AOT_FMULT_DELAY:
                fx.step((fx.state_.high_speed ? 3u : 7u) * (fx.state_.clock_select ? 1u : 2u));
                break;
        }
    }

    static FxAotHost bind(SuperFx& fx) {
        auto& s = fx.state_;
        return FxAotHost{
            &fx, s.r, &s.ram_address, &s.src_reg, &s.dst_reg,
            &s.program_bank, &s.program_read_buffer,
            &s.flags.zero, &s.flags.carry, &s.flags.sign, &s.flags.overflow,
            &s.flags.alt1, &s.flags.alt2, &s.flags.prefix,
            begin, finish, operand, write_reg, read_ram, write_ram, service,
#if SUPERFX3_AOT
            fx.aot_yield_,
#else
            nullptr,
#endif
            &fx.r15_changed_
        };
    }
};

FxAotHost fx_aot_bind(SuperFx& core) { return FxAotAccess::bind(core); }

#if SUPERFX3_AOT
namespace {
uint32_t rotate_right(uint32_t value, unsigned bits) {
    return (value >> bits) | (value << (32u - bits));
}

// SHA-256 over the complete FX-visible image, including mirrors. Hashing occurs
// before bus startup, never in a cartridge IRQ or an execution-service slice.
void sha256_block(uint32_t* hash, const uint8_t* bytes) {
    static constexpr uint32_t constants[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
    };
    uint32_t words[64];
    for (unsigned i = 0; i < 16; ++i)
        words[i] = (static_cast<uint32_t>(bytes[i * 4]) << 24) |
                   (static_cast<uint32_t>(bytes[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(bytes[i * 4 + 2]) << 8) | bytes[i * 4 + 3];
    for (unsigned i = 16; i < 64; ++i) {
        const uint32_t a = words[i - 15], b = words[i - 2];
        words[i] = words[i - 16] + (rotate_right(a, 7) ^ rotate_right(a, 18) ^ (a >> 3)) +
                   words[i - 7] + (rotate_right(b, 17) ^ rotate_right(b, 19) ^ (b >> 10));
    }
    uint32_t a = hash[0], b = hash[1], c = hash[2], d = hash[3];
    uint32_t e = hash[4], f = hash[5], g = hash[6], h = hash[7];
    for (unsigned i = 0; i < 64; ++i) {
        const uint32_t first = h + (rotate_right(e, 6) ^ rotate_right(e, 11) ^ rotate_right(e, 25)) +
                               ((e & f) ^ (~e & g)) + constants[i] + words[i];
        const uint32_t second = (rotate_right(a, 2) ^ rotate_right(a, 13) ^ rotate_right(a, 22)) +
                                ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + first;
        d = c; c = b; b = a; a = first + second;
    }
    hash[0] += a; hash[1] += b; hash[2] += c; hash[3] += d;
    hash[4] += e; hash[5] += f; hash[6] += g; hash[7] += h;
}
}

bool SuperFx::configure_aot(const FxAotModule* module) {
    if (running()) return false;
    aot_ = nullptr;
    if (!module || module->abi_version != FX_AOT_ABI_VERSION || !module->has_rom_identity ||
        !module->run || !backend_.rom_read || config_.chip != FxChip::FX3 ||
        config_.timing != FxTiming::Unlimited)
        return false;
    const uint32_t generation = backend_.rom_generation ? backend_.rom_generation(backend_.context) : 0;
    uint32_t hash[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t block[64];
    for (uint32_t offset = 0; offset < FX_AOT_ROM_SIZE; offset += sizeof(block)) {
        for (uint32_t i = 0; i < sizeof(block); ++i)
            block[i] = backend_.rom_read(backend_.context, offset + i);
        sha256_block(hash, block);
    }
    std::memset(block, 0, sizeof(block));
    block[0] = 0x80;
    constexpr uint32_t bits = FX_AOT_ROM_SIZE * 8u;
    for (unsigned i = 0; i < 4; ++i)
        block[63u - i] = static_cast<uint8_t>(bits >> (i * 8));
    sha256_block(hash, block);
    uint8_t digest[32];
    for (unsigned i = 0; i < 32; ++i)
        digest[i] = static_cast<uint8_t>(hash[i / 4] >> ((3u - i % 4) * 8));
    if (std::memcmp(digest, module->rom_sha256, sizeof(digest)) != 0 ||
        (backend_.rom_generation && backend_.rom_generation(backend_.context) != generation))
        return false;
    aot_generation_ = generation;
    aot_ = module;
    return true;
}

bool SuperFx::aot_enabled() const {
    return aot_ && (!backend_.rom_generation || backend_.rom_generation(backend_.context) == aot_generation_);
}
#endif
