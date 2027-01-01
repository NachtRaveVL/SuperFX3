/*
 * NR-RetroWorks SuperFX3 Firmware
 * Copyright (C) 2026 NR-RetroWorks
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3 or later.
 */

#include <atomic>

#include "fx_sync.h"
#include "fx/fx_timing.h"
#include "pico/stdlib.h"
#include "snes_pio.h"
#include "qspi_bus.h"
#include "fx_backend.h"
#include "hardware/regs/addressmap.h"

#include "pico.h"
#include "pico/sync.h"

static constexpr uint32_t FX_SYNC_COMMAND_COUNT = 256;                  ///< Entries in the cross-core command ring.
/// Wrap mask for command-ring indices.
static constexpr uint32_t FX_SYNC_COMMAND_MASK = FX_SYNC_COMMAND_COUNT - 1;

static constexpr uint32_t FX_SYNC_ACCESS_ROM = 1u << 0;                 ///< Published SNES ROM-access permission bit.
static constexpr uint32_t FX_SYNC_ACCESS_RAM = 1u << 1;                 ///< Published SNES RAM-access permission bit.

/// Mutations that must be serialized at a core-1 instruction boundary.
enum class FxSyncCommandType : uint8_t {
    CpuWrite,                          // Forward a captured SNES CPU write to the FX core.
    Reset                              // Reset the FX core state.
};

/// One cross-core mutation; no shared FxState writes while the GSU runs.
struct FxSyncCommand {
    uint16_t addr;                     // SNES register/address associated with the command.
    uint8_t value;                     // Data byte written by the SNES CPU.
    FxSyncCommandType type;            // Operation core 1 should perform.
};

static_assert((FX_SYNC_COMMAND_COUNT & FX_SYNC_COMMAND_MASK) == 0);
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "Cross-core snapshots require lock-free 32-bit atomics on RP2350.");
static_assert(std::atomic<bool>::is_always_lock_free,
              "Cross-core ownership flags require lock-free bool atomics on RP2350.");

static SuperFx* g_fx = nullptr;
static FxBackend g_backend {};

static FxSyncCommand g_commands[FX_SYNC_COMMAND_COUNT] {};
static std::atomic<uint32_t> g_command_write {0};
static std::atomic<uint32_t> g_command_read {0};
static std::atomic<bool> g_command_overflow {false};

static critical_section_t g_state_gate;
static constexpr uint32_t FX_OWNER_CORE1 = 1u << 0;                   ///< Core 1 owns GSU state.
static constexpr uint32_t FX_OWNER_PRODUCER = 1u << 1;                ///< Native CPU write in progress.
static constexpr uint32_t FX_OWNER_VIDEO = 1u << 2;                   ///< Video owns upper shared RAM.
static constexpr uint32_t FX_OWNER_EPOCH = 1u << 3;                   ///< Invalidates a concurrent STOP handoff.
static std::atomic<uint32_t> g_owner {0};

static __force_inline bool fx_sync_core1_owned(std::memory_order order) {
    return (g_owner.load(order) & FX_OWNER_CORE1) != 0;
}

static __force_inline bool fx_sync_video_owned(std::memory_order order) {
    return (g_owner.load(order) & FX_OWNER_VIDEO) != 0;
}
static std::atomic<bool> g_irq_clear_pending {false};
static std::atomic<uint32_t> g_runtime_snapshot {0};
static std::atomic<uint32_t> g_access_snapshot {FX_SYNC_ACCESS_ROM | FX_SYNC_ACCESS_RAM};
static std::atomic<bool> g_sd_reset {false};
static std::atomic<uint32_t> g_sd_reset_position {0};

// Enters the short cross-core gate used when ownership of FxState can change.
static __force_inline void fx_sync_lock_state() {
    critical_section_enter_blocking(&g_state_gate);
}

// Leaves the short cross-core FxState ownership gate.
static __force_inline void fx_sync_unlock_state() {
    critical_section_exit(&g_state_gate);
}

// Packs the low SFR byte for the lock-free runtime snapshot.
static inline uint8_t fx_sync_flags_low(const FxState& state) {
    return static_cast<uint8_t>((state.flags.zero << 1) |
                                (state.flags.carry << 2) |
                                (state.flags.sign << 3) |
                                (state.flags.overflow << 4) |
                                (state.flags.running << 5) |
                                (state.flags.rom_read_pending << 6));
}

// Packs the high SFR byte for the lock-free runtime snapshot.
static inline uint8_t fx_sync_flags_high(const FxState& state) {
    return static_cast<uint8_t>((state.flags.alt1 << 0) |
                                (state.flags.alt2 << 1) |
                                (state.flags.imm_low << 2) |
                                (state.flags.imm_high << 3) |
                                (state.flags.prefix << 4) |
                                (state.flags.irq << 7));
}

// Builds the current SNES ROM/RAM ownership snapshot.
static inline uint32_t fx_sync_access_state(const SuperFx& fx) {
    const FxState& state = fx.state();
    uint32_t access = 0;

    if (fx.config().chip == FxChip::FX3 || !state.flags.running || !state.gsu_rom_access)
        access |= FX_SYNC_ACCESS_ROM;
    if (fx.config().chip == FxChip::FX3 || !state.flags.running || !state.gsu_ram_access)
        access |= FX_SYNC_ACCESS_RAM;

    return access;
}

// Publishes R15, status flags, and memory ownership for core-0 reads.
static void __not_in_flash_func(fx_sync_publish_state)() {
    const FxState& state = g_fx->state();

    uint8_t flags_high = fx_sync_flags_high(state);
    if (g_irq_clear_pending.load(std::memory_order_acquire))
        flags_high &= 0x7F;

    const uint32_t snapshot = static_cast<uint32_t>(state.r[15]) |
                              (static_cast<uint32_t>(fx_sync_flags_low(state)) << 16) |
                              (static_cast<uint32_t>(flags_high) << 24);

    const uint32_t access = fx_sync_access_state(*g_fx);
    const uint32_t previous_access = g_access_snapshot.exchange(access, std::memory_order_release);

    // FIXME: Publish GSU ownership and runtime status as one versioned snapshot.
    // They are separate atomics today, so core 0 can observe new access ownership with old
    // status, or the reverse. Add a generation counter or another linearization mechanism.

    // ROM ownership is also consumed directly by the PIO read state machine. Notify it only
    // when that bit changes so core 1 does not poke PIO on every instruction.
    if ((previous_access ^ access) & FX_SYNC_ACCESS_ROM)
        snes_pio_request_rom_ownership((access & FX_SYNC_ACCESS_ROM) == 0);

    g_runtime_snapshot.store(snapshot, std::memory_order_release);
}

// Queues one SNES-side state mutation for core 1 at an instruction boundary.
// Full queues are reported to the bus owner; the IRQ must not wait for core 1.
static bool __not_in_flash_func(fx_sync_queue_command)(FxSyncCommandType type, uint16_t addr = 0, uint8_t value = 0) {
    const uint32_t write = g_command_write.load(std::memory_order_relaxed);
    const uint32_t next = (write + 1) & FX_SYNC_COMMAND_MASK;

    if (next == g_command_read.load(std::memory_order_acquire)) {
        g_command_overflow.store(true, std::memory_order_release);
        return false;
    } else {
        g_commands[write] = {addr, value, type};
        g_command_write.store(next, std::memory_order_release);
        return true;
    }
}

// Removes the next pending cross-core command from the single-producer queue.
static bool fx_sync_pop_command(FxSyncCommand& command) {
    const uint32_t read = g_command_read.load(std::memory_order_relaxed);

    if (read == g_command_write.load(std::memory_order_acquire))
        return false;
    else {
        command = g_commands[read];
        g_command_read.store((read + 1) & FX_SYNC_COMMAND_MASK, std::memory_order_release);
        return true;
    }
}

#if SUPERFX3_AOT
static bool fx_sync_aot_yield(void*) {
    return g_command_read.load(std::memory_order_acquire) != g_command_write.load(std::memory_order_acquire) ||
           g_irq_clear_pending.load(std::memory_order_acquire);
}
#endif

void fx_sync_init(SuperFx& fx, const FxBackend& backend) {
    g_fx = &fx;
    g_backend = backend;
#if SUPERFX3_AOT
    fx.set_aot_yield(fx_sync_aot_yield);
#endif

    g_command_write.store(0, std::memory_order_relaxed);
    g_command_read.store(0, std::memory_order_relaxed);
    g_command_overflow.store(false, std::memory_order_relaxed);

    critical_section_init(&g_state_gate);

    g_owner.store(0, std::memory_order_relaxed);
    g_irq_clear_pending.store(false, std::memory_order_relaxed);
    g_sd_reset.store(false, std::memory_order_relaxed);

    fx_sync_publish_state();
}

bool fx_sync_core1_service() {
    if (!fx_sync_core1_owned(std::memory_order_acquire))
        return false;

    // SFR-high reads clear IRQ at the next core-1 instruction boundary without consuming queue space.
    if (g_irq_clear_pending.exchange(false, std::memory_order_acq_rel))
        g_fx->cpu_read(0x3031);

    FxSyncCommand command {};

    // FIXME: Verify CPU-write ordering relative to GSU instruction boundaries.
    // Core 1 drains the entire command ring before running the next GSU instruction, which is
    // deterministic but may collapse several real bus writes into one boundary. Test STOP/GO
    // and ownership-sensitive sequences against hardware or trusted traces.
    while (fx_sync_pop_command(command)) {
        switch (command.type) {
            case FxSyncCommandType::CpuWrite:
                g_fx->cpu_write(command.addr, command.value);
                break;

            case FxSyncCommandType::Reset:
                g_fx->reset();
                g_irq_clear_pending.store(false, std::memory_order_release);
                break;

        }
    }

    if (g_fx->config().timing == FxTiming::Accurate)
        g_fx->run_realtime(time_us_32(),
#if SUPERFX3_PAL
                           fx_timing::PAL_MASTER_HZ
#else
                           fx_timing::NTSC_MASTER_HZ
#endif
        );
    else if (g_fx->running()) {
#if SUPERFX3_AOT
        g_fx->run_unlimited(g_fx->aot_enabled() ? 16u : 1u);
#else
        g_fx->run_unlimited(1);
#endif
    }

    fx_sync_publish_state();

    if (!g_fx->running()) {
        // The gate serializes legacy ownership changes; the epoch CAS below
        // independently protects native writes without stalling Core 0.
        fx_sync_lock_state();

        // Snapshot before checking the queue. A completed native producer changes
        // the epoch, even if its busy bit was already cleared before this CAS.
        uint32_t owner = g_owner.load(std::memory_order_acquire);
        const bool commands_pending = g_command_read.load(std::memory_order_acquire) !=
                                      g_command_write.load(std::memory_order_acquire);
        const bool irq_clear_pending = g_irq_clear_pending.load(std::memory_order_acquire);

        if (!commands_pending && !irq_clear_pending && !(owner & FX_OWNER_PRODUCER))
            g_owner.compare_exchange_strong(owner, owner & ~FX_OWNER_CORE1,
                                            std::memory_order_acq_rel, std::memory_order_relaxed);

        fx_sync_unlock_state();
    }

    return true;
}

uint8_t __not_in_flash_func(fx_sync_cpu_read)(uint16_t addr) {
    // Note: Keep the SNES-facing service path in SRAM so an XIP cache miss cannot stretch a PIO transaction.
    // NOTE: Open-bus reads mirror the core's Nintendo-style 0xFF policy instead of MesenCE's 0x00 fallback.

    // Preserve the external address for SuperFx::cpu_read(), which owns FX3's
    // mirrored $7000-$7FFF decode. A canonical copy is used only for snapshots.
    const uint16_t external_addr = addr;
    if (g_fx->config().chip == FxChip::FX3 && (addr & 0xF000) == 0x7000) {
        if ((addr & 0x0300) == 0x0300) return 0xFF;
        addr = static_cast<uint16_t>(0x3000 | (addr & 0x03FF));
    } else
        addr &= 0x33FF;

    fx_sync_lock_state();

    if (!fx_sync_core1_owned(std::memory_order_relaxed)) {
        const uint8_t value = g_fx->cpu_read(external_addr);
        fx_sync_publish_state();
        fx_sync_unlock_state();
        return value;
    }

    fx_sync_unlock_state();

    const uint32_t snapshot = g_runtime_snapshot.load(std::memory_order_acquire);
    const uint16_t r15 = static_cast<uint16_t>(snapshot);
    const uint8_t sfr_low = static_cast<uint8_t>(snapshot >> 16);
    const uint8_t sfr_high = static_cast<uint8_t>(snapshot >> 24);

    // These reads remain valid while core 1 owns FxState. Handle them before
    // looking at the GO/running bit: after STOP there is a short handoff window
    // where the published snapshot is stopped but core 1 has not released state yet.
    if (g_fx->config().chip == FxChip::FX3) {
        if (addr == 0x301E)
            return static_cast<uint8_t>(r15);
        if (addr == 0x301F)
            return static_cast<uint8_t>(r15 >> 8);
    }

    switch (addr) {
        case 0x3030:
            return sfr_low;

        case 0x3031:
            // Only clear an IRQ that this published snapshot says was already pending.
            // Arming a deferred clear from an IRQ=0 read could erase a later STOP IRQ
            // that occurs after the CPU's read, which is not the hardware ordering.

            // NOTE: Restarting the GSU while an older IRQ is still pending can let a later
            // STOP race this deferred clear, so the clear still lacks event-level identity.
            if (!(sfr_high & 0x80))
                return sfr_high;

            g_irq_clear_pending.store(true, std::memory_order_release);

            if (g_backend.set_irq)
                g_backend.set_irq(g_backend.context, false);

            fx_sync_lock_state();

            if (!fx_sync_core1_owned(std::memory_order_relaxed)) {
                g_fx->cpu_read(0x3031);
                g_irq_clear_pending.store(false, std::memory_order_release);
                fx_sync_publish_state();
            }

            fx_sync_unlock_state();
            return sfr_high;

        case 0x303B:
            return g_fx->config().chip == FxChip::FX3 ? 0x52 : 0x04;

        default:
            break;
    }

    if (!(sfr_low & 0x20)) {
        // Core 1 may have released ownership since the first check above. Retry
        // once so ordinary stopped-state registers do not unnecessarily appear as open bus.
        fx_sync_lock_state();

        if (!fx_sync_core1_owned(std::memory_order_relaxed)) {
            const uint8_t value = g_fx->cpu_read(external_addr);
            fx_sync_publish_state();

            fx_sync_unlock_state();
            return value;
        }

        fx_sync_unlock_state();
    }

    // While core 1 still owns a running (or handoff-pending) state, only the
    // snapshot-safe registers above are exposed to the SNES CPU.
    return 0xFF;
}

uint8_t __not_in_flash_func(fx_sync_priority_cpu_read)(uint16_t addr) {
    // Only core 0 can transfer stopped state to core 1. Acquiring false
    // therefore grants a stable stopped-state read without a cross-core gate.
    const uint16_t canonical = static_cast<uint16_t>(0x3000u | (addr & 0x03FFu));
    if ((addr & 0x0300u) == 0x0300u)
        return 0xFF;
    const uint32_t snapshot = g_runtime_snapshot.load(std::memory_order_acquire);
    if (canonical == 0x3030u) return static_cast<uint8_t>(snapshot >> 16);
    if (canonical == 0x3031u) return static_cast<uint8_t>(snapshot >> 24);
    if (canonical == 0x303Bu) return 0x52;
    if (canonical == 0x301Eu) return static_cast<uint8_t>(snapshot);
    if (canonical == 0x301Fu) return static_cast<uint8_t>(snapshot >> 8);
    if (!fx_sync_core1_owned(std::memory_order_acquire))
        return g_fx->cpu_read(addr);
    return 0xFF;
}

bool __not_in_flash_func(fx_sync_cpu_write)(uint16_t addr, uint8_t value) {
    fx_sync_lock_state();

    if (fx_sync_video_owned(std::memory_order_acquire)) {
        fx_sync_unlock_state();
        return true;
    }

    if (fx_sync_core1_owned(std::memory_order_relaxed)) {
        // Queue every register write while core 1 owns state_. SuperFx::cpu_write()
        // applies the architectural running-state restrictions when the command
        // reaches the instruction boundary. This avoids making that decision
        // from a potentially one-instruction-old snapshot.
        const bool queued = fx_sync_queue_command(FxSyncCommandType::CpuWrite, addr, value);

        fx_sync_unlock_state();
        return queued;
    }

    g_fx->cpu_write(addr, value);
    fx_sync_publish_state();

    if (g_fx->running())
        g_owner.fetch_or(FX_OWNER_CORE1, std::memory_order_release);

    fx_sync_unlock_state();
    return true;
}

bool __not_in_flash_func(fx_sync_priority_cpu_write)(uint16_t addr, uint8_t value) {
    const uint32_t owner = g_owner.fetch_or(FX_OWNER_PRODUCER, std::memory_order_acq_rel);
    bool accepted = true;
    if (!(owner & FX_OWNER_VIDEO)) {
        if (owner & FX_OWNER_CORE1) {
            accepted = fx_sync_queue_command(FxSyncCommandType::CpuWrite, addr, value);
        } else {
            g_fx->cpu_write(addr, value);
            fx_sync_publish_state();
            if (g_fx->running())
                g_owner.fetch_or(FX_OWNER_CORE1, std::memory_order_release);
        }
    }
    // Clear the producer bit and advance the epoch in a single RMW so Core 1
    // cannot release stopped state based on a pre-write queue observation.
    g_owner.fetch_add(FX_OWNER_EPOCH - FX_OWNER_PRODUCER, std::memory_order_release);
    return accepted;
}

uint8_t __not_in_flash_func(fx_sync_cpu_ram_read)(uint32_t addr) {
    // The published permission and atomic backend are independent of FxState.
    if (!(g_access_snapshot.load(std::memory_order_acquire) & FX_SYNC_ACCESS_RAM))
        return 0xFF;
    return g_backend.ram_read ? g_backend.ram_read(g_backend.context, addr) : 0xFF;
}

void __not_in_flash_func(fx_sync_cpu_ram_write)(uint32_t addr, uint8_t value) {
    if (addr >= 0x10000u && fx_sync_video_owned(std::memory_order_acquire))
        return;
    if (!(g_access_snapshot.load(std::memory_order_acquire) & FX_SYNC_ACCESS_RAM))
        return;
    if (g_backend.ram_write)
        g_backend.ram_write(g_backend.context, addr, value);
}

void __not_in_flash_func(fx_sync_priority_ram_write)(uint32_t addr, uint8_t value,
                                                    std::atomic<uint8_t>* ram) {
    if (addr >= 0x10000u && fx_sync_video_owned(std::memory_order_acquire))
        return;
    if (ram)
        ram[addr].store(value, std::memory_order_relaxed);
    else if (g_backend.ram_write)
        g_backend.ram_write(g_backend.context, addr, value);
}

bool __not_in_flash_func(fx_sync_rom_access_allowed)() {
    if (fx_sync_core1_owned(std::memory_order_acquire))
        return (g_access_snapshot.load(std::memory_order_acquire) & FX_SYNC_ACCESS_ROM) != 0;

    fx_sync_lock_state();

    const bool allowed = (fx_sync_access_state(*g_fx) & FX_SYNC_ACCESS_ROM) != 0;

    fx_sync_unlock_state();
    return allowed;
}

bool __not_in_flash_func(fx_sync_ram_access_allowed)() {
    if (fx_sync_core1_owned(std::memory_order_acquire))
        return (g_access_snapshot.load(std::memory_order_acquire) & FX_SYNC_ACCESS_RAM) != 0;

    fx_sync_lock_state();

    const bool allowed = (fx_sync_access_state(*g_fx) & FX_SYNC_ACCESS_RAM) != 0;

    fx_sync_unlock_state();
    return allowed;
}

// Nintendo documents this blocked-ROM dummy pattern and the independent
// host sanity test checks all 16 low-address combinations.
uint8_t __not_in_flash_func(fx_sync_blocked_rom_value)(uint32_t addr) {
    if (addr & 0x01)
        return 0x01;

    switch (addr & 0x0E) {
        case 0x04:
            return 0x04;
        case 0x0A:
            return 0x08;
        case 0x0E:
            return 0x0C;
        default:
            return 0x00;
    }
}

bool fx_sync_idle() {
    return !fx_sync_core1_owned(std::memory_order_acquire);
}

bool fx_sync_reset() {
    fx_sync_lock_state();

    if (fx_sync_core1_owned(std::memory_order_relaxed)) {
        const bool queued = fx_sync_queue_command(FxSyncCommandType::Reset);

        if (queued) {
            g_irq_clear_pending.store(true, std::memory_order_release);
            if (g_backend.set_irq)
                g_backend.set_irq(g_backend.context, false);
        }

        fx_sync_unlock_state();
        return queued;
    }

    g_fx->reset();
    g_irq_clear_pending.store(false, std::memory_order_release);
    fx_sync_publish_state();

    fx_sync_unlock_state();
    return true;
}

bool fx_sync_sd_begin() {
    fx_sync_lock_state();
    bool safe = g_fx && g_fx->config().chip == FxChip::FX3;
#ifndef SUPERFX3_TEST
    const uintptr_t state = reinterpret_cast<uintptr_t>(g_fx);
    safe = safe && state >= SRAM_BASE && state <= SRAM_END - sizeof(SuperFx) &&
        fx_backend_sd_safe(g_backend);
#endif
    if (safe) {
        g_owner.fetch_or(FX_OWNER_CORE1, std::memory_order_release);
        fx_sync_publish_state();
    }
    fx_sync_unlock_state();
    return safe;
}

uint8_t __not_in_flash_func(fx_sync_sd_cpu_read)(uint16_t addr) {
    // Core 1 cannot drain writes until Core 0 retires these SD IRQ roots.
    return g_fx->cpu_read(addr);
}

bool __not_in_flash_func(fx_sync_sd_cpu_write)(uint16_t addr, uint8_t value) {
    if (fx_sync_video_owned(std::memory_order_acquire)) return true;
    const bool queued = fx_sync_queue_command(FxSyncCommandType::CpuWrite, addr, value);
    const uint32_t used = (g_command_write.load(std::memory_order_acquire) -
                          g_command_read.load(std::memory_order_acquire)) & FX_SYNC_COMMAND_MASK;
    if (!queued || used >= FX_SYNC_COMMAND_COUNT / 2u)
        qspi_bus_audio_cancel();
    return queued;
}

uint8_t __not_in_flash_func(fx_sync_sd_ram_read)(uint32_t addr) {
    return g_backend.ram_read ? g_backend.ram_read(g_backend.context, addr) : 0xFF;
}

void __not_in_flash_func(fx_sync_sd_ram_write)(uint32_t addr, uint8_t value) {
    if (addr >= 0x10000u && fx_sync_video_owned(std::memory_order_acquire)) return;
    if (g_backend.ram_write)
        g_backend.ram_write(g_backend.context, addr, value);
}

void __not_in_flash_func(fx_sync_sd_reset)() {
    if (!fx_sync_queue_command(FxSyncCommandType::Reset)) {
        g_sd_reset_position.store(g_command_write.load(std::memory_order_acquire),
                                 std::memory_order_relaxed);
        g_sd_reset.store(true, std::memory_order_release);
    }
    qspi_bus_audio_cancel();
}

void fx_sync_sd_drain_writes() {
    // Called on core 1 only after XIP is restored. Do not execute guest instructions here.
    FxSyncCommand command {};
    for (uint32_t i = 0; i <= FX_SYNC_COMMAND_COUNT; ++i) {
        if (g_sd_reset.load(std::memory_order_acquire) &&
            g_command_read.load(std::memory_order_acquire) ==
                g_sd_reset_position.load(std::memory_order_relaxed)) {
            fx_sync_lock_state();
            g_fx->reset();
            fx_sync_publish_state();
            fx_sync_unlock_state();
            g_sd_reset.store(false, std::memory_order_release);
        }
        if (i == FX_SYNC_COMMAND_COUNT || !fx_sync_pop_command(command))
            break;
        fx_sync_lock_state();
        if (command.type == FxSyncCommandType::Reset)
            g_fx->reset();
        else
            g_fx->cpu_write(command.addr, command.value);
        fx_sync_publish_state();
        fx_sync_unlock_state();
    }
}

bool fx_sync_video_acquire() {
    fx_sync_lock_state();
    uint32_t owner = g_owner.load(std::memory_order_acquire);
    // Reserve the state before examining it; a native write needs no gate.
    bool available = g_fx && g_fx->config().chip == FxChip::FX3 &&
        !(owner & (FX_OWNER_CORE1 | FX_OWNER_PRODUCER | FX_OWNER_VIDEO)) &&
        g_owner.compare_exchange_strong(owner, owner | FX_OWNER_VIDEO,
                                        std::memory_order_acq_rel, std::memory_order_relaxed);
    if (available && (g_fx->running() ||
        g_command_read.load(std::memory_order_acquire) != g_command_write.load(std::memory_order_acquire))) {
        g_owner.fetch_and(~FX_OWNER_VIDEO, std::memory_order_release);
        available = false;
    }
    fx_sync_unlock_state();
    return available;
}

void fx_sync_video_release() {
    g_owner.fetch_and(~FX_OWNER_VIDEO, std::memory_order_release);
}
