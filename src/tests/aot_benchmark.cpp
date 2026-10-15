#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <iterator>

#include "test_support.h"

extern "C" const FxAotModule runtime_module;

static void launch(TestSuperFx& fx) {
    fx.cpu_write(0x701E, 0);
    fx.cpu_write(0x701F, 1);
}

int main(int argc, char** argv) {
    test_require(argc == 2, "expected benchmark FX ROM path");
    std::ifstream input(argv[1], std::ios::binary);
    TestMemory memory;
    memory.rom.assign(std::istreambuf_iterator<char>(input), {});
    TestSuperFx fx;
    fx.init(fx3_config, make_test_backend(memory));
    fx.cpu_write(0x7034, 1);
    using Clock = std::chrono::steady_clock;
    std::array<double, 7> interpreted{}, native{}, hashes{};
    constexpr unsigned launches = 200000;
    for (unsigned sample = 0; sample < interpreted.size(); ++sample) {
        for (unsigned mode = 0; mode < 2; ++mode) {
            const bool compiled = ((sample + mode) & 1u) != 0;
            const auto hash_start = Clock::now();
            const bool matched = fx.configure_aot(compiled ? &runtime_module : nullptr);
            if (compiled) {
                test_require(matched, "benchmark ROM identity mismatch");
                hashes[sample] = std::chrono::duration<double, std::milli>(Clock::now() - hash_start).count();
            }
            launch(fx); fx.run_unlimited(256); // Warm instruction cache before timing.
            const auto start = Clock::now();
            for (unsigned iteration = 0; iteration < launches; ++iteration) {
                launch(fx);
                fx.run_unlimited(256);
            }
            const double elapsed = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
            (compiled ? native : interpreted)[sample] = elapsed / launches;
            test_require(!fx.running() && fx.state().r[15] == 0 && fx.state().r[0] == 0x80 &&
                         memory.ram[0x20] == 0x45 && memory.ram[0x21] == 0x12,
                         "benchmark workload result changed");
        }
    }
    std::sort(interpreted.begin(), interpreted.end());
    std::sort(native.begin(), native.end());
    std::sort(hashes.begin(), hashes.end());
    std::puts("HOST benchmark only; these are not RP2350 timings.");
    std::printf("ALU/branch/RAM kernel, median of 7 x %u launches:\n", launches);
    std::printf("Interpreter: %.3f us/launch; AOT: %.3f us/launch; ratio: %.3fx\n",
                interpreted[3], native[3], interpreted[3] / native[3]);
    std::printf("Complete 3 MiB identity check: %.3f ms (host median)\n", hashes[3]);
}
