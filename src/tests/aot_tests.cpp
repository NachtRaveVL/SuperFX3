#include <fstream>
#include <iterator>
#include <cstring>
#include <random>

#include "test_support.h"
#include "../fx/fx_aot.h"

extern "C" uint32_t single_run(FxAotHost*, uint32_t);
extern "C" uint32_t kernel_run(FxAotHost*, uint32_t);
extern "C" uint32_t wrap_run(FxAotHost*, uint32_t);

static bool durable_save(void*) { return true; }

static void compare(const TestSuperFx& interpreted, const TestMemory& left,
                    const TestSuperFx& translated, const TestMemory& right) {
    test_require(std::memcmp(&interpreted.state(), &translated.state(), sizeof(FxState)) == 0,
                 "AOT architectural state differs from interpreter");
    test_require(left.ram == right.ram && left.irq == right.irq,
                 "AOT memory/IRQ differs from interpreter");
    test_require(std::memcmp(interpreted.cache_, translated.cache_, sizeof(interpreted.cache_)) == 0 &&
                 std::memcmp(interpreted.cache_valid_, translated.cache_valid_, sizeof(interpreted.cache_valid_)) == 0,
                 "AOT instruction cache differs from interpreter");
    test_require(interpreted.stopped_ == translated.stopped_ &&
                 interpreted.wait_for_ram_access_ == translated.wait_for_ram_access_ &&
                 interpreted.wait_for_rom_access_ == translated.wait_for_rom_access_,
                 "AOT execution/ownership state differs from interpreter");
}

static void single_instructions() {
    TestMemory left, right;
    TestSuperFx interpreted, translated;
    std::mt19937 random(0xA072350);
    for (auto& byte : left.rom) byte = static_cast<uint8_t>(random());
    right.rom = left.rom;
    for (unsigned opcode = 0; opcode < 256; ++opcode) {
        for (unsigned variant = 0; variant < 32; ++variant) {
            interpreted.init(fx3_config, make_test_backend(left));
            translated.init(fx3_config, make_test_backend(right));
            auto& state = interpreted.state_;
            const uint16_t edges[] = {0, 1, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF};
            for (unsigned i = 0; i < 16; ++i)
                state.r[i] = variant < 16 ? edges[(variant + i) % 9] : static_cast<uint16_t>(random());
            state.cache_base = variant < 16 ? 0 : 0x9000;
            state.r[15] = 0x9000;
            state.program_bank = 1;
            state.program_read_buffer = static_cast<uint8_t>(opcode);
            state.flags.running = true;
            state.flags.alt1 = (variant & 1) != 0;
            state.flags.alt2 = (variant & 2) != 0;
            state.flags.prefix = (variant & 4) != 0;
            state.flags.carry = (variant & 8) != 0;
            state.flags.zero = (variant & 16) != 0;
            state.flags.sign = (random() & 1) != 0;
            state.flags.overflow = (random() & 1) != 0;
            state.src_reg = static_cast<uint8_t>(random() % 16);
            state.dst_reg = static_cast<uint8_t>(random() % 16);
            state.high_speed = (variant & 8) != 0;
            state.clock_select = (variant & 16) != 0;
            state.gsu_rom_access = true;
            state.gsu_ram_access = true;
            state.ram_address = 0x4321;
            state.ram_bank = static_cast<uint8_t>(variant & 1);
            state.rom_bank = 0x40;
            state.rom_delay = 4;
            state.flags.rom_read_pending = true;
            state.ram_delay = 4;
            state.ram_write_address = 0x1234;
            state.ram_write_value = 0xAB;
            translated.state_ = state;
            interpreted.stopped_ = translated.stopped_ = false;
            auto host = fx_aot_bind(translated);
            const uint32_t retired = single_run(&host, 1);
            if (retired != 1) {
                std::fprintf(stderr, "opcode %02X variant %u did not retire\n", opcode, variant);
                std::exit(1);
            }
            interpreted.execute();
            if (std::memcmp(&interpreted.state(), &translated.state(), sizeof(FxState)) != 0) {
                std::fprintf(stderr, "opcode %02X variant %u\n", opcode, variant);
                const auto* a = reinterpret_cast<const uint8_t*>(&interpreted.state());
                const auto* b = reinterpret_cast<const uint8_t*>(&translated.state());
                for (size_t i = 0; i < sizeof(FxState); ++i)
                    if (a[i] != b[i]) std::fprintf(stderr, "  byte %zu: %02X != %02X\n", i, a[i], b[i]);
            }
            compare(interpreted, left, translated, right);
        }
    }
}

static void kernels(const char* path) {
    TestMemory left, right;
    std::ifstream input(path, std::ios::binary);
    const std::vector<uint8_t> code((std::istreambuf_iterator<char>(input)), {});
    test_require(!code.empty(), "missing generated kernel fixture");
    std::copy(code.begin(), code.end(), left.rom.begin() + 0x8100);
    right.rom = left.rom;
    TestSuperFx interpreted, translated;
    interpreted.init(fx3_config, make_test_backend(left));
    translated.init(fx3_config, make_test_backend(right));
    interpreted.cpu_write(0x7034, 1);
    translated.cpu_write(0x7034, 1);
    interpreted.cpu_write(0x701E, 0x00);
    interpreted.cpu_write(0x701F, 0x01);
    translated.cpu_write(0x701E, 0x00);
    translated.cpu_write(0x701F, 0x01);
    auto host = fx_aot_bind(translated);
    uint32_t native = 0;
    unsigned fallback = 0;
    while (translated.running() && native + fallback < 1000) {
        const uint32_t count = kernel_run(&host, 7);
        if (count) {
            native += count;
            for (uint32_t i = 0; i < count; ++i) interpreted.execute();
        } else {
            translated.execute(); interpreted.execute(); fallback++;
        }
        compare(interpreted, left, translated, right);
    }
    test_require(!translated.running() && native > 20 && fallback == 1,
                 "kernel did not complete through native code after pipeline priming");
    test_require(right.ram[0x20] == 0x45 && right.ram[0x21] == 0x12,
                 "diagnostic ALU/store result is wrong");
    test_require(translated.state().r[0] == 0x80 && translated.state().r[15] == 0,
                 "branch delay slot or STOP completion is wrong");
    test_require(kernel_run(&host, 7) == 0, "stopped core executed native code");

    for (unsigned test : {0x140u, 0x180u, 0x1A0u, 0x1C0u, 0x10180u}) {
        const unsigned entry = test & 0xFFFFu;
        const bool save_ok = test > 0xFFFFu;
        auto left_backend = make_test_backend(left);
        auto right_backend = make_test_backend(right);
        if (save_ok) left_backend.save = right_backend.save = durable_save;
        interpreted.init(fx3_config, left_backend);
        translated.init(fx3_config, right_backend);
        for (auto* fx : {&interpreted, &translated}) {
            fx->cpu_write(0x7034, 1);
            fx->cpu_write(0x7038, 0x10); // Non-default SCBR.
            fx->cpu_write(0x703A, 1);    // 4bpp.
            fx->cpu_write(0x701E, static_cast<uint8_t>(entry));
            fx->cpu_write(0x701F, static_cast<uint8_t>(entry >> 8));
        }
        unsigned total = 0;
        while (translated.running() && total < 100) {
            const uint32_t count = kernel_run(&host, 3);
            if (count) {
                for (uint32_t i = 0; i < count; ++i) interpreted.execute();
                total += count;
            } else {
                translated.execute(); interpreted.execute(); total++;
            }
            compare(interpreted, left, translated, right);
        }
        test_require(!translated.running() && (entry == 0x180 && !save_ok ? translated.state().save_failed && translated.state().r[15] != 0 : !translated.state().save_failed && translated.state().r[15] == 0),
                     "graphics/LOOP/jump/save kernel did not complete");
        if (entry == 0x140)
            test_require(translated.state().r[3] == 0x0A,
                         "4bpp PLOT/RPIX at non-default SCBR is wrong");
        if (entry == 0x1A0)
            test_require(translated.state().r[0] == 3,
                         "LOOP delay slots were not preserved");
    }

    translated.reset();
    translated.state_.flags.running = true;
    translated.stopped_ = false;
    translated.state_.program_bank = 1;
    translated.state_.r[15] = 0x101;
    translated.state_.program_read_buffer = 0xFF; // Does not match the compiled IWT.
    const FxState before = translated.state();
    test_require(kernel_run(&host, 4) == 0 &&
                 std::memcmp(&before, &translated.state(), sizeof(before)) == 0,
                 "opcode mismatch consumed state before fallback");
    translated.state_.program_read_buffer = 0xF1;
    test_require(kernel_run(&host, 0) == 0, "zero instruction budget executed code");
    translated.state_.program_bank = 0x70;
    test_require(kernel_run(&host, 4) == 0, "executable SRAM was translated");
}

static void pc_wrap() {
    TestMemory left, right;
    left.rom[0xFFFF] = 0xA0;
    left.rom[0] = 0x81;
    left.rom[1] = 0x00;
    right.rom = left.rom;
    TestSuperFx interpreted, translated;
    interpreted.init(fx3_config, make_test_backend(left));
    translated.init(fx3_config, make_test_backend(right));
    interpreted.state_.program_bank = 0x40;
    interpreted.state_.r[15] = 0;
    interpreted.state_.program_read_buffer = 0xA0;
    interpreted.state_.flags.running = true;
    interpreted.stopped_ = translated.stopped_ = false;
    translated.state_ = interpreted.state_;
    auto host = fx_aot_bind(translated);
    const uint32_t count = wrap_run(&host, 2);
    test_require(count == 2, "wraparound kernel did not retire two instructions");
    interpreted.execute(); interpreted.execute();
    compare(interpreted, left, translated, right);
    test_require(translated.state().r[0] == 0xFF81, "IBT did not sign-extend across R15 wrap");
}

int main(int argc, char** argv) {
    test_require(argc == 2, "expected kernel fixture path");
    single_instructions();
    kernels(argv[1]);
    pc_wrap();
    std::puts("aot_tests: PASS (256 opcodes x 32 variants, kernels, fallback, wrap)");
}
