/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "fx_state.h"
#include "fx_aot.h"

#ifdef SUPERFX3_TEST
/// Test-only access to internal processor state.
struct TestSuperFx;
#endif

/// Memory, IRQ and persistence callbacks shared by hardware and host tests.
struct FxBackend {
    void* context;                                                      ///< Opaque context passed to each backend callback.

    uint8_t (*rom_read)(void* context, uint32_t offset);                ///< Reads one byte from the linear GSU/FX ROM backend.
    uint8_t (*cpu_rom_read)(void* context, uint32_t address);           ///< Reads one byte using the SNES CPU-side ROM mapping.
    uint8_t (*ram_read)(void* context, uint32_t address);               ///< Callback used to read a byte from CPU-visible FX SRAM.

    void (*ram_write)(void* context, uint32_t address, uint8_t value);  ///< Writes CPU-visible FX SRAM.
    void (*set_irq)(void* context, bool asserted);                      ///< Callback used to assert or release the GSU IRQ line.
    bool (*save)(void* context) = nullptr;                              ///< Synchronously persists SRAM; returns after XIP and core lockout are restored.
#if SUPERFX3_AOT
    uint32_t (*rom_generation)(void* context) = nullptr;                ///< Changes before installed ROM is modified.
#endif
};

/// Portable GSU execution core; platform access is isolated behind callbacks.
class SuperFx {
public:
    // Core control

    /// Initializes the SuperFX core with a chip configuration and platform backend.
    void init(const FxConfig& config, const FxBackend& backend);
    /// Returns the emulated GSU state and pipelines to their power-on state.
    void reset();

    // Execution

    /// Advances the core using the timing mode selected by the active chip configuration.
    void run(uint32_t snes_master_clock, uint32_t unlimited_budget);
    /// Advances GSU1/GSU2 against the supplied free-running SNES master-clock count.
    void run_accurate(uint32_t snes_master_clock);
    /// Paces legacy execution against a monotonic microsecond clock without starving bus events.
    void run_realtime(uint32_t now_us, uint32_t master_hz);
    /// Executes up to the requested number of instructions without wall-clock pacing.
    void run_unlimited(uint32_t instruction_budget);
    /// Executes the currently prefetched opcode and advances R15 when the instruction did not change it.
    void execute();

#if SUPERFX3_AOT
    /// Enables a matching ROM-specific module while stopped; otherwise uses the interpreter.
    bool configure_aot(const FxAotModule* module);
    /// True only while the native module still matches the installed ROM.
    bool aot_enabled() const;
    /// Installs a boundary callback so native slices cannot starve queued bus events.
    void set_aot_yield(bool (*yield)(void*)) { aot_yield_ = yield; }
#endif

    // SNES CPU register interface

    /// Reads the SNES-visible GSU register/cache interface.
    uint8_t cpu_read(uint16_t addr);
    /// Writes the SNES-visible GSU register/cache interface and applies start/ownership side effects.
    void cpu_write(uint16_t addr, uint8_t value);

    // SNES CPU ROM / RAM interface

    /// Performs a SNES-side ROM read while honoring original GSU ownership rules.
    uint8_t cpu_rom_read(uint32_t addr);
    /// Performs a SNES-side RAM read while honoring original GSU ownership rules.
    uint8_t cpu_ram_read(uint32_t addr);

    /// Performs a SNES-side RAM write when the CPU currently owns RAM access.
    void cpu_ram_write(uint32_t addr, uint8_t value);

    /// Returns whether the SNES CPU may currently access cartridge ROM.
    bool rom_access_allowed() const;
    /// Returns whether the SNES CPU may currently access GSU RAM.
    bool ram_access_allowed() const;
    /// Returns the open/blocked ROM pattern produced while the GSU owns ROM.
    uint8_t blocked_rom_value(uint32_t addr) const;

    /// Translates a logical GSU ROM address into a linear physical ROM offset.
    bool gsu_rom_offset(uint32_t address, uint32_t& offset);

    // State access

    /// Returns whether the GSU is currently executing instructions.
    bool running() const { return state_.flags.running; }
    /// Returns a read-only view of the complete emulated GSU state.
    const FxState& state() const { return state_; }
    /// Returns the active chip and timing configuration.
    const FxConfig& config() const { return config_; }

private:
    friend struct FxAotAccess;
#ifdef SUPERFX3_TEST
    friend struct TestSuperFx;
#endif

    // Core state

    FxConfig config_{};                                                 ///< Active hardware and timing configuration.
    FxBackend backend_{};                                               ///< Memory and IRQ interface.
    FxState state_{};                                                   ///< Complete mutable processor state.

#if SUPERFX3_AOT
    const FxAotModule* aot_ = nullptr;                                  ///< Native module verified against the installed FX ROM.
    uint32_t aot_generation_ = 0;                                       ///< ROM generation checked during identity verification.
    bool (*aot_yield_)(void*) = nullptr;                                ///< Requests a host boundary before the next instruction.
#endif

    // Program cache

    uint8_t cache_[512]{};                                              ///< 512-byte GSU instruction cache.
    bool cache_valid_[32]{};                                            ///< Valid flag for each 16-byte cache line.

    // Execution state

    bool r15_changed_ = false;                                          ///< Prevents the normal PC increment after an explicit R15 write.
    bool wait_for_rom_access_ = false;                                  ///< Core is stalled until GSU ROM access is granted.
    bool wait_for_ram_access_ = false;                                  ///< Core is stalled until GSU RAM access is granted.
    bool stopped_ = true;                                               ///< Core is currently halted or waiting on an external condition.

    // Accurate timing state

    bool timing_initialized_ = false;                                   ///< Indicates whether the master-clock timing baseline has been established.
    uint32_t last_master_clock_ = 0;                                    ///< Previous SNES master-clock sample used to calculate elapsed time.
    uint32_t wall_last_us_ = 0;
    uint32_t wall_fraction_ = 0;
    uint64_t wall_target_ = 0;
    bool wall_initialized_ = false;
    uint64_t target_cycles_ = 0;                                        ///< GSU cycle count the accurate-timing core should run toward.

    // Core execution helpers

    /// Consumes the prefetched opcode and refills the program-read pipeline.
    uint8_t read_opcode();
    /// Consumes one immediate operand byte and advances the program-read pipeline.
    uint8_t read_operand();
    /// Reads the next program byte through the GSU cache or mapped ROM/RAM path.
    uint8_t read_program_byte();
    /// Returns the register selected by the current source prefix state.
    uint16_t read_src() const;

    /// Writes a value through the register selected by the current destination prefix state.
    void write_dst(uint16_t value);
    /// Writes a GSU register while applying the R14 and R15 architectural side effects.
    void write_reg(uint8_t reg, uint16_t value);

    /// Clears ALT/prefix state and restores the default R0 source and destination.
    void reset_prefix();
    /// Recomputes whether instruction execution is stopped by halt or memory ownership.
    void update_running_state();

    // Status register helpers

    /// Packs the low byte of the GSU status register from the internal flag state.
    uint8_t flags_low() const;
    /// Packs the high byte of the GSU status register from the internal flag state.
    uint8_t flags_high() const;

    // Cache

    /// Marks every program-cache line invalid without changing its stored bytes.
    void invalidate_cache();
    /// Fetches one 16-byte program-cache line from the current program bank.
    void fill_cache_line(uint16_t cache_addr);

    // Timing / pipeline

    /// Advances emulated GSU time and retires pending ROM/RAM pipeline operations.
    void step(uint32_t cycles);

    /// Advances time until the current buffered ROM operation can complete.
    void wait_rom_operation();
    /// Advances time until the current delayed RAM write can complete.
    void wait_ram_operation();
    /// Stops execution when the SNES has not granted the GSU ROM ownership.
    void wait_for_rom_access();
    /// Stops execution when the SNES has not granted the GSU RAM ownership.
    void wait_for_ram_access();

    // GSU memory access

    /// Waits for pending ROM activity, maps a GSU address, and reads one byte from ROM.
    uint8_t read_rom(uint32_t address);
    /// Waits for and returns the buffered GSU ROM-read result.
    uint8_t read_rom_buffer();
    /// Waits for pending RAM activity and reads one byte using RAMB and a 16-bit RAM-relative address.
    uint8_t read_ram(uint16_t address);
    /// Reads one byte from the $70-$71 program-RAM mapping without applying RAMB.
    uint8_t read_program_ram(uint32_t address);

    /// Queues one byte for the delayed GSU RAM-write pipeline.
    void write_ram(uint16_t address, uint8_t value);

    // Opcode decoder

    /// Decodes one opcode byte and dispatches it to the matching GSU instruction handler.
    void execute_opcode(uint8_t opcode);
    /// Handles an opcode that has no implemented GSU operation.
    void unimplemented(uint8_t opcode);

    // Opcodes $00-$3F

    /// Drains pending writes before reporting STOP or SAVE_AND_STOP completion.
    void op_stop();
    /// Retires pending prefixes even when no register or memory changes.
    void op_nop();
    /// Invalidates only when the cache base changes, preserving valid cached instructions.
    void op_cache();
    /// Preserves the shifted-out bit as carry for subsequent arithmetic.
    void op_lsr();
    /// Uses the preceding carry as the new low bit.
    void op_rol();
    /// Applies the signed branch operand when the decoded branch condition is true.
    void op_branch(bool condition);
    /// WITH turns destination selection into a register transfer.
    void op_to(uint8_t reg);
    /// Selects the source/destination register used by the following prefixed instruction.
    void op_with(uint8_t reg);
    /// Uses the delayed write pipeline so stores retain their ordering.
    void op_store(uint8_t reg);
    /// Keeps the hardware loop counter and branch target in R12/R13.
    void op_loop();
    /// Sets the ALT1 prefix for the next instruction.
    void op_alt1();
    /// Sets the ALT2 prefix for the next instruction.
    void op_alt2();
    /// Sets both ALT prefixes for the next instruction.
    void op_alt3();

    // Opcodes $40-$9F

    /// Honors pending RAM writes before returning a byte or word.
    void op_load(uint8_t reg);
    /// ALT1 selects a pixel read rather than a cached plot.
    void op_plot_rpix();
    /// Updates arithmetic result flags after exchanging byte lanes.
    void op_swap();
    /// ALT1 changes plot options rather than the color register.
    void op_color_cmode();
    /// Updates sign and zero without changing carry.
    void op_not();
    /// ALT controls carry-in and immediate/register operand selection.
    void op_add(uint8_t reg);
    /// CMP updates flags without writing a destination.
    void op_sub_compare(uint8_t reg);
    /// Keeps legacy arithmetic separate from FX3 MERGE command dispatch.
    void op_merge();
    /// ALT selects complement and immediate/register operand behavior.
    void op_and_bic(uint8_t reg);
    /// ALT selects signedness and operand form; the multiplier delay is modeled.
    void op_mult(uint8_t reg);
    /// Reuses the last RAM address for buffered writeback.
    void op_sbk();
    /// Forms the return pointer relative to the pipelined PC.
    void op_link(uint8_t value);
    /// Promotes the signed low byte before updating the result flags.
    void op_sex();
    /// Preserves sign during division/shift and exposes the shifted-out bit.
    void op_asr();
    /// Uses the preceding carry as the new high bit.
    void op_ror();
    /// Long jumps change the program bank and invalidate stale cache state.
    void op_jmp(uint8_t reg);
    /// Uses byte-width sign and zero semantics.
    void op_lob();
    /// ALT1 also retains the low product word in R4.
    void op_fmult_lmult();

    // Opcodes $A0-$FF

    /// Short memory operands are word addresses; IBT instead sign-extends the immediate.
    void op_ibt_sms_lms(uint8_t reg);
    /// WITH converts source selection into a flag-setting transfer.
    void op_from(uint8_t reg);
    /// Uses byte-width flags, not the zero-extended register sign.
    void op_hib();
    /// ALT selects operation and operand form without disturbing carry.
    void op_or_xor(uint8_t reg);
    /// Preserves carry and overflow while updating the destination.
    void op_inc(uint8_t reg);
    /// Bank changes wait for buffered operations targeting the old bank.
    void op_getc_ramb_romb();
    /// Preserves carry and overflow while updating the destination.
    void op_dec(uint8_t reg);
    /// Consumes the buffered ROM result with ALT-selected byte placement.
    void op_getb();
    /// ALT selects a RAM transfer instead of a literal 16-bit value.
    void op_iwt_lm_sm(uint8_t reg);

    // Graphics

    /// Applies COLOR register nibble rules to a newly fetched pixel value.
    uint8_t get_color(uint8_t value);
    /// Calculates the GSU tile index for the active screen-height/object mode.
    uint16_t get_tile_index(uint8_t x, uint8_t y);
    /// Calculates the byte address of a GSU tile scanline in planar RAM.
    uint32_t get_tile_address(uint8_t x, uint8_t y);

    /// Reads one GSU pixel from the planar screen buffer.
    uint8_t read_pixel(uint8_t x, uint8_t y);
    /// Draws one pixel through the GSU plot cache (FX3 mode 3 extends the same path to 8bpp).
    void draw_pixel(uint8_t x, uint8_t y);

    /// Returns whether the active color is transparent for the current bit depth.
    bool is_transparent_pixel() const;
    /// Moves the primary plot cache into the secondary writeback slot.
    void flush_primary_cache(uint8_t x, uint8_t y);
    /// Converts cached chunky pixels into GSU bitplanes and writes them to RAM.
    void write_pixel_cache(FxPixelCache& cache);

    // FX3 extensions

    /// Dispatches the FX3 MERGE command number stored in R0.
    void process_fx3_command();
    /// Fills a range of FX3 tile columns with the hardware-compatible clear pattern.
    void fx3_clear(uint8_t first_block, uint8_t last_block);
};

// Keep these small opcode helpers visible to the compiler without requiring LTO.
inline uint16_t SuperFx::read_src() const {
    return state_.r[state_.src_reg];
}

// Mesen-derived: closely follows MesenCE Gsu::WriteDestReg().
inline void SuperFx::write_dst(uint16_t value) {
    write_reg(state_.dst_reg, value);
}

// Mesen-derived: closely follows MesenCE Gsu::WriteRegister(), including R14/R15 side effects.
inline void SuperFx::write_reg(uint8_t reg, uint16_t value) {
    reg &= 0x0F;
    state_.r[reg] = value;

    if (reg == 14) {
        // Writing R14 initiates a buffered ROM read.
        state_.flags.rom_read_pending = true;
        state_.rom_delay = state_.clock_select ? 5 : 6;
    } else if (reg == 15) {
        // Suppress normal end-of-instruction PC increment.
        r15_changed_ = true;
    }
}

// Mesen-derived: closely follows MesenCE Gsu::ResetFlags().
inline void SuperFx::reset_prefix() {
    state_.flags.prefix = false;
    state_.flags.alt1 = false;
    state_.flags.alt2 = false;

    state_.src_reg = 0;
    state_.dst_reg = 0;
}
