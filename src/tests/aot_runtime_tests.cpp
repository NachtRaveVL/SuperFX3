#include <fstream>
#include <iterator>
#include <cstring>

#include "test_support.h"
#include "../platform/rp2350/fx_sync.h"
#include "../platform/rp2350/qspi_bus.h"

void qspi_bus_audio_cancel() { test_fail("unexpected SD cancellation"); }

extern "C" const FxAotModule runtime_module;
extern "C" uint32_t runtime_run(FxAotHost*, uint32_t);

void snes_pio_request_rom_ownership(bool) {}

struct AotMemory : TestMemory {
    uint32_t generation = 0;
    uint32_t reads = 0;
    bool reset_on_write = false;
    bool save_ok = false;
    bool change_during_hash = false;
    unsigned saves = 0;
    TestSuperFx* fx = nullptr;
};

static uint32_t native_retired = 0;
static uint32_t counted_run(FxAotHost* host, uint32_t budget) {
    const uint32_t retired = runtime_run(host, budget);
    test_require(retired <= budget, "native module exceeded its budget");
    native_retired += retired;
    return retired;
}
static uint8_t rom_read(void* context, uint32_t offset) {
    auto& memory = *static_cast<AotMemory*>(context);
    memory.reads++;
    if (memory.change_during_hash && memory.reads == FX_AOT_ROM_SIZE / 2) {
        memory.generation++;
        memory.change_during_hash = false;
    }
    return offset < memory.rom.size() ? memory.rom[offset] : 0xFF;
}
static uint32_t generation(void* context) { return static_cast<AotMemory*>(context)->generation; }
static void ram_write(void* context, uint32_t address, uint8_t value) {
    auto& memory = *static_cast<AotMemory*>(context);
    test_ram_write(&memory, address, value);
    if (memory.reset_on_write && address == 0x20) {
        memory.reset_on_write = false;
        test_require(fx_sync_reset(), "native-time reset was not queued");
    }
}
static bool save(void* context) {
    auto& memory = *static_cast<AotMemory*>(context);
    test_require(!memory.fx->running() && memory.fx->state().r[15] != 0,
                 "SAVE published completion before persistence");
    memory.saves++;
    return memory.save_ok;
}
static void launch(uint16_t entry = 0x100) {
    test_require(fx_sync_cpu_write(0x7034, 1), "PBR write failed");
    test_require(fx_sync_cpu_write(0x701E, static_cast<uint8_t>(entry)), "R15 low write failed");
    test_require(fx_sync_cpu_write(0x701F, static_cast<uint8_t>(entry >> 8)), "R15 high write failed");
}
static void finish(TestSuperFx& fx) {
    for (unsigned i = 0; i < 200 && fx.running(); ++i) {
        const uint32_t before = native_retired;
        test_require(fx_sync_core1_service(), "Core 1 lost execution ownership");
        test_require(native_retired - before <= 16, "Core 1 native slice exceeded 16 instructions");
    }
    test_require(!fx.running() && fx_sync_cpu_read(0x701E) == 0 && fx_sync_cpu_read(0x701F) == 0,
                 "native/fallback STOP did not publish R15 completion");
}

int main(int argc, char** argv) {
    test_require(argc == 2, "expected FX-visible payload path");
    std::ifstream input(argv[1], std::ios::binary);
    AotMemory memory;
    memory.rom.assign(std::istreambuf_iterator<char>(input), {});
    test_require(memory.rom.size() == FX_AOT_ROM_SIZE, "wrong runtime payload size");
    auto backend = make_test_backend(memory);
    backend.rom_read = rom_read;
    backend.ram_write = ram_write;
    backend.rom_generation = generation;
    backend.save = save;
    TestSuperFx fx;
    memory.fx = &fx;
    fx.init(fx3_config, backend);
    FxAotModule module = runtime_module;
    module.run = counted_run;
    test_require(fx.configure_aot(&module) && fx.aot_enabled() && memory.reads == FX_AOT_ROM_SIZE,
                 "matching full-image SHA-256 did not enable native execution");
    fx_sync_init(fx, backend);
    launch();
    finish(fx);
    test_require(native_retired > 20 && memory.ram[0x20] == 0x45 && memory.ram[0x21] == 0x12,
                 "Core 1 did not execute the compiled ALU/store kernel");
    const uint32_t previous = native_retired;
    launch(); finish(fx);
    test_require(native_retired > previous, "repeated native launch failed");

    test_require(fx_sync_reset() && fx.aot_enabled(), "ordinary reset lost verified AOT binding");
    memory.reset_on_write = true;
    launch();
    const uint32_t before_reset = native_retired;
    fx_sync_core1_service();
    test_require(!memory.reset_on_write && fx.running() && native_retired - before_reset < 16,
                 "compiled block did not yield to a reset queued during RAM retirement");
    const uint32_t after_yield = native_retired;
    fx_sync_core1_service();
    test_require(!fx.running() && fx.state().r[15] == 0 && native_retired == after_yield,
                 "queued reset allowed further native execution");

    const uint32_t before_save = native_retired;
    launch(0x180);
    for (unsigned i = 0; i < 20 && fx.running(); ++i) fx_sync_core1_service();
    test_require(!fx.running() && native_retired == before_save + 2 && memory.saves == 1 && fx.state().save_failed && fx.state().r[15] != 0 && !memory.irq,
                 "native failed SAVE falsely completed");
    memory.save_ok = true;
    launch(0x180); finish(fx);
    test_require(memory.saves == 2 && !fx.state().save_failed && fx.aot_enabled() && !memory.irq,
                 "native successful SAVE lost durable completion or ROM binding");

    memory.generation++;
    test_require(!fx.aot_enabled(), "ROM programming did not invalidate native binding");
    const uint32_t before_fallback = native_retired;
    launch(); finish(fx);
    test_require(native_retired == before_fallback, "invalidated ROM still ran native instructions");
    test_require(fx.configure_aot(&module), "unchanged image did not revalidate while stopped");

    memory.rom.back() ^= 1; // Beyond all compiled instructions and the canonical first MiB.
    test_require(!fx.configure_aot(&module) && !fx.aot_enabled(),
                 "mismatched mirrored tail enabled native code");
    launch();
    fx.execute(); // Prime the interpreter pipeline to a compiled entry.
    auto unverified_host = fx_aot_bind(fx);
    const FxState before_unverified = fx.state();
    test_require(runtime_run(&unverified_host, 1) == 0 &&
                 std::memcmp(&before_unverified, &fx.state(), sizeof(FxState)) == 0,
                 "direct native entry bypassed failed identity validation");
    finish(fx);
    test_require(native_retired == before_fallback, "mismatched image did not use interpreter");
    memory.rom.back() ^= 1;
    memory.reads = 0;
    memory.change_during_hash = true;
    test_require(!fx.configure_aot(&module) && !fx.aot_enabled(),
                 "ROM changed during hashing but native execution was enabled");
    auto invalid = module;
    invalid.has_rom_identity = false;
    test_require(!fx.configure_aot(&invalid), "unbound binary module was enabled");
    invalid = module; invalid.abi_version++;
    test_require(!fx.configure_aot(&invalid), "incompatible module ABI was enabled");
    fx.init(fx1_config, backend);
    test_require(!fx.configure_aot(&module), "legacy GSU mode accepted an FX3 native module");
    std::puts("aot_runtime_tests: PASS (identity, Core 1 slices, reset yield, invalidation, fallback)");
}
