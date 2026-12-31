#include <algorithm>
#include "test_support.h"
#include "gsu_vectors.h"

int main() {
    for (const auto& v : vectors) {
        TestMemory memory;
        std::fill(memory.rom.begin(), memory.rom.end(), 0xFF);
        std::copy_n(v.code, v.code_size, memory.rom.begin() + 0x8000u + v.base);
        memory.rom[0xFFFD] = 0x5F;
        memory.rom[0xFFFE] = 0x60;
        memory.rom[0xFFFF] = 0x6F;
        for (size_t i = 0; i < v.count; ++i) {
            const auto poison = static_cast<uint16_t>(v.expected[i] ^ 0xFFFFu);
            memory.ram[0x400 + 2*i] = static_cast<uint8_t>(poison);
            memory.ram[0x401 + 2*i] = static_cast<uint8_t>(poison >> 8);
        }
        SuperFx fx;
        fx.init(fx3_config, make_test_backend(memory));
        fx.cpu_write(0x7037, 0x20);
        fx.cpu_write(0x7039, 1);
        fx.cpu_write(0x7038, 0x40);
        fx.cpu_write(0x703A, 0x03);
        fx.cpu_write(0x7034, 1);
        fx.cpu_write(0x701E, static_cast<uint8_t>(v.base));
        fx.cpu_write(0x701F, static_cast<uint8_t>(v.base >> 8));
        for (int i = 0; i < 200 && fx.running(); ++i)
            fx.run_unlimited(64);
        test_require(!fx.running(), "diagnostic instruction kernel timed out");
        test_require(fx.cpu_read(0x701E) == 0 && fx.cpu_read(0x701F) == 0, "diagnostic kernel failed to publish completion");
        for (size_t i = 0; i < v.count; ++i) {
            const unsigned actual = unsigned(memory.ram[0x400+2*i]) |
                                    (unsigned(memory.ram[0x401+2*i]) << 8);
            if (actual != v.expected[i]) {
                std::fprintf(stderr, "%s case %zu: expected %04X, actual %04X (hex words)\n",
                             v.name, i, unsigned(v.expected[i]), actual);
                return 1;
            }
        }
        std::printf("%s: PASS (%zu checks)\n", v.name, v.count);
    }

    TestMemory memory;
    std::fill(memory.rom.begin(), memory.rom.end(), 0xFF);
    std::copy_n(pio_worker_code, sizeof(pio_worker_code),
                memory.rom.begin() + 0x8000u + pio_worker_base);
    memory.rom[0xFFFF] = 0x6F;
    SuperFx fx;
    fx.init(fx3_config, make_test_backend(memory));
    fx.cpu_write(0x7037, 0x20);
    fx.cpu_write(0x7039, 1);
    fx.cpu_write(0x7034, 1);
    fx.cpu_write(0x701E, static_cast<uint8_t>(pio_worker_base));
    fx.cpu_write(0x701F, static_cast<uint8_t>(pio_worker_base >> 8));
    const auto heartbeat = [&] {
        return unsigned(memory.ram[0x802]) | (unsigned(memory.ram[0x803]) << 8);
    };
    fx.run_unlimited(256);
    test_require(fx.running() && memory.ram[0x804] == 0x6F && memory.ram[0x805] == 0,
                 "PIO worker failed to run/read ROM");
    const unsigned previous = heartbeat();
    fx.run_unlimited(256);
    test_require(fx.running() && heartbeat() != previous, "PIO worker heartbeat stalled");
    memory.ram[0x800] = 1;
    for (unsigned i = 0; i < 16 && fx.running(); ++i)
        fx.run_unlimited(64);
    test_require(!fx.running() && fx.cpu_read(0x701E) == 0 && fx.cpu_read(0x701F) == 0,
                 "PIO worker failed to stop on CPU request");
    std::puts("PIO worker: PASS (ROM, heartbeat, stop)");
}
