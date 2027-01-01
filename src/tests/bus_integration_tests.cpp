#include <cstdint>
#include <cstdio>
#include <deque>
#include <cstring>

#include "pico.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "test_hardware.h"

#include "../audio/fx3_audio_stream.h"
#include "../platform/rp2350/fx_sync.h"
#include "../platform/rp2350/snes_bus.h"
#include "../platform/rp2350/snes_bus_layout.h"
#include "../platform/rp2350/snes_pio.h"
#include "test_support.h"

static constexpr unsigned PIO0_INDEX = 0;
static constexpr unsigned PIO1_INDEX = 1;
static constexpr unsigned PIO2_INDEX = 2;
static constexpr unsigned CONTROL_SM = 0;
static constexpr unsigned WRITE_ADDRESS_SM = 1;
static constexpr unsigned WRITE_TRIGGER_SM = 0;
static constexpr unsigned WRITE_CAPTURE_SM = 1;
static constexpr unsigned RESET_SM = 2;
static constexpr unsigned READ_SM = 0;

static uint32_t capture_word(uint8_t bank, uint16_t addr, uint8_t data) {
    const uint32_t address = (static_cast<uint32_t>(bank) << 16) | addr;
    return (snes_pack_address_raw(address) << SNES_CAPTURE_ADDR_RAW_SHIFT) |
           (static_cast<uint32_t>(snes_pack_data_raw(data)) << SNES_CAPTURE_DATA_SHIFT);
}

static void inject_write(uint8_t bank, uint16_t addr, uint8_t data) {
    sdk_test::set_pio_rx(PIO1_INDEX, WRITE_CAPTURE_SM, capture_word(bank, addr, data));
    sdk_test::set_pio_interrupt(PIO1_INDEX, 1);
    sdk_test::trigger_irq(sdk_test::pio_irq_num(PIO1_INDEX));
}

static void put_address_on_bus(uint8_t bank, uint16_t addr) {
    const uint32_t address = (static_cast<uint32_t>(bank) << 16) | addr;
    sdk_test::set_gpio_mask(SNES_ADDR_MASK, snes_address_to_gpio(address));
}

static uint32_t inject_read_word(uint8_t bank, uint16_t addr, bool cart_selected = false) {
    put_address_on_bus(bank, addr);
    sdk_test::set_gpio_level(SNES_I_CART_N_PIN, !cart_selected);
    sdk_test::set_gpio_level(SNES_I_SRAM_SEL_N_PIN, bank != 0x70 && bank != 0x71);
    sdk_test::set_pio_interrupt(PIO2_INDEX, 0);
    sdk_test::trigger_irq(sdk_test::pio_irq_num(PIO2_INDEX));
    return sdk_test::pio[PIO2_INDEX].tx[READ_SM] & 0x7FFFFFFFu;
}

static uint8_t inject_read(uint8_t bank, uint16_t addr) {
    const uint32_t response = inject_read_word(bank, addr);
    return snes_unpack_data_raw(static_cast<uint8_t>((response >> 1) & 0xFFu));
}

static void init_bus(SuperFx& fx, TestMemory& memory, const FxConfig& config) {
    sdk_test::reset_hardware();
    const FxBackend backend = make_test_backend(memory);
    fx.init(config, backend);
    fx_sync_init(fx, backend);
    snes_bus_init();
    test_require(sdk_test::gpio_pullup[SNES_ROM_RD_N_PIN] &&
                 sdk_test::gpio_pullup[SNES_ROM_WR_N_PIN] &&
                 sdk_test::gpio_pullup[SNES_I_RD_N_PIN] &&
                 sdk_test::gpio_pullup[SNES_I_WR_N_PIN], "weak strobe pull-ups missing");
    snes_pio_set_rom_map(SnesRomMap::Fx3Physical);
    sdk_test::set_gpio_level(SNES_PRES_PIN, SNES_PRES_ACTIVE_LEVEL);
    test_require(snes_bus_start(fx) == nullptr, "SNES bus initialization failed");
}

static bool control_bit(unsigned pin) {
    return sdk_test::gpio_level[pin];
}

static void require_control_word(uint8_t word, const char* message) {
    for (unsigned bit = 0; bit < SNES_LOCAL_CONTROL_COUNT; ++bit) {
        const bool expected = (word & (1u << bit)) != 0;
        if (control_bit(SNES_LOCAL_CONTROL_BASE + bit) != expected)
            test_require(false, message);
    }
}

static void require_translated_strobes_input(const char* message) {
    test_require(!sdk_test::gpio_dir[SNES_I_RD_N_PIN] &&
                     !sdk_test::gpio_dir[SNES_I_WR_N_PIN], message);
}

static void test_routed_packers() {
    const auto require_address_round_trip = [](uint32_t value) {
        test_require(snes_unpack_address_raw(snes_pack_address_raw(value)) == value,
                     "routed address pack/unpack lost a bit");
        test_require(snes_address_from_gpio(snes_address_to_gpio(value)) == value,
                     "routed address GPIO conversion lost a bit");
    };
    require_address_round_trip(0);
    require_address_round_trip(0x00FFFFFFu);
    for (uint32_t offset = 0; offset < 0x20000; ++offset)
        test_require(snes_native_ram_offset(snes_address_to_gpio(0x700000u | offset)) == offset,
                     "native SRAM offset fast path lost a routed bit");
    for (unsigned bit = 0; bit < 24; ++bit) {
        require_address_round_trip(1u << bit);
        require_address_round_trip(0x00FFFFFFu ^ (1u << bit));
    }
    uint32_t address = 0x2350B5u;
    for (unsigned iteration = 0; iteration < 10000; ++iteration) {
        address = (address * 1664525u + 1013904223u) & 0x00FFFFFFu;
        require_address_round_trip(address);
    }
    for (uint32_t value = 0; value < 256; ++value) {
        const auto byte = static_cast<uint8_t>(value);
        test_require(snes_unpack_data_raw(snes_pack_data_raw(byte)) == byte,
                     "routed data pack/unpack lost a bit");
        test_require(snes_data_from_gpio(snes_data_to_gpio(byte)) == byte,
                     "routed data GPIO conversion lost a bit");
    }
}

static void test_fx3_frontend_round_trip() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);

    require_control_word(SNES_CONTROL_CONSOLE_IDLE,
                         "startup did not select the console-listening control state");
    require_translated_strobes_input("startup drove /I_RD or /I_WR");
    test_require(!sdk_test::gpio_dir[SNES_I_RESET_N_PIN],
                 "startup left local /I_RST driving while /C_OE was enabled");
    test_require(sdk_test::gpio_level[SNES_O_IRQ_N_PIN],
                 "startup asserted /O_IRQ");
    test_require(sdk_test::pio[PIO0_INDEX].enabled[CONTROL_SM] &&
                     sdk_test::pio[PIO0_INDEX].enabled[WRITE_ADDRESS_SM] &&
                     sdk_test::pio[PIO1_INDEX].enabled[WRITE_TRIGGER_SM] &&
                     sdk_test::pio[PIO1_INDEX].enabled[WRITE_CAPTURE_SM] &&
                     sdk_test::pio[PIO1_INDEX].enabled[RESET_SM] &&
                     sdk_test::pio[PIO2_INDEX].enabled[READ_SM],
                 "PIO startup did not enable the routed bus frontend");
    test_require(sdk_test::pio[PIO0_INDEX].enabled == std::array<bool, 4>{true, true, true, true} &&
                 sdk_test::pio[PIO1_INDEX].enabled == std::array<bool, 4>{true, true, true, true} &&
                 sdk_test::pio[PIO2_INDEX].enabled == std::array<bool, 4>{true, true, false, false},
                 "native priority PIO did not enable independent NOR/translator controls");

    inject_write(0x00, 0x7038, 0x55);
    test_require(fx.state().screen_base == 0x55,
                 "captured routed register write did not reach the core");

    inject_write(0x70, 0x1234, 0xA5);
    test_require(memory.ram[0x1234] == 0xA5,
                 "captured routed SRAM write did not reach the backend");

    test_require(inject_read(0x00, 0x703B) == 0x52,
                 "routed register read returned the wrong byte");
    test_require(inject_read(0x70, 0x1234) == 0xA5,
                 "routed SRAM read returned the wrong byte");

    snes_pio_set_rom_map(SnesRomMap::Fx3, 8u * 1024u);
    inject_write(0x70, 0x3234, 0x6C);
    test_require(memory.ram[0x1234] == 0x6C && inject_read(0x71, 0xF234) == 0x6C,
                 "declared SRAM size did not mirror the CPU-visible window");
    snes_pio_set_rom_map(SnesRomMap::Fx3, 0);
    inject_write(0x70, 0x1234, 0x99);
    test_require(memory.ram[0x1234] == 0x6C &&
                     inject_read_word(0x70, 0x1234, true) == 0,
                 "ROM-only cartridge exposed shared SRAM to the CPU");
}

static void test_noncartridge_reads_do_not_drive() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    for (uint8_t bank : {uint8_t{0x7E}, uint8_t{0x7F}}) {
        test_require(inject_read_word(bank, 0x7000) == 0,
                     "cartridge drove a response for a SNES work-RAM read");
    }
    test_require((inject_read_word(0x00, 0x7300) & 1u) != 0,
                 "reserved FX3 register window lost its driven open-bus response");
    test_require(inject_read_word(0x72, 0x8000, true) == 0,
                 "extended ROM bank was incorrectly disabled");
    snes_pio_set_rom_map(SnesRomMap::ExLoRom);
    for (uint8_t bank : {uint8_t{0x70}, uint8_t{0x71}, uint8_t{0x72}, uint8_t{0x7D}})
        test_require(inject_read_word(bank, 0x8000, true) == 0,
                     "ExLoROM upper-bank data hidden by SRAM/open bus");
    test_require(inject_read_word(0x70, 0x1000, true) != 0,
                 "ExLoROM low SRAM window missing");
    snes_pio_set_rom_map(SnesRomMap::ExHiRom);
    for (uint8_t bank : {uint8_t{0x70}, uint8_t{0x71}, uint8_t{0x72}, uint8_t{0x7D}})
        test_require(inject_read_word(bank, 0x1000, true) == 0,
                     "ExHiROM full-bank data hidden by SRAM/open bus");
    inject_write(0x20, 0x703B, 0xA6);
    test_require(inject_read(0x20, 0x703B) == 0xA6,
                 "ExHiROM SRAM shadowed by FX3 register mirrors");
    inject_write(0x20, fx3_audio::HDMA_BASE, 0x3C);
    test_require(inject_read(0x20, fx3_audio::HDMA_BASE) == 0x3C,
                 "FX3 audio window shadowed ExHiROM SRAM");
}

static void test_fx3_audio_host_window() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    fx3_audio_init({});

    inject_write(0x00, static_cast<uint16_t>(fx3_audio::MMIO_BASE +
                                             fx3_audio::AssetIdLow), 0x5A);
    test_require(inject_read(0x00, static_cast<uint16_t>(fx3_audio::MMIO_BASE +
                                                         fx3_audio::AssetIdLow)) == 0x5A,
                 "FX3 audio host write did not reach the explicit MMIO block");
    inject_write(0x00, static_cast<uint16_t>(fx3_audio::MMIO_BASE +
                                             fx3_audio::Command),
                 static_cast<uint8_t>(Fx3AudioCommand::Play));
    fx3_audio_task();
    test_require(inject_read(0x00, static_cast<uint16_t>(fx3_audio::MMIO_BASE +
                                                         fx3_audio::Status)) ==
                     static_cast<uint8_t>(Fx3AudioStatus::Error) &&
                     inject_read(0x00, static_cast<uint16_t>(fx3_audio::MMIO_BASE +
                                                             fx3_audio::Error)) ==
                         static_cast<uint8_t>(Fx3AudioError::Unavailable),
                 "PLAY did not fail safely when SD is unavailable");
    test_require(inject_read(0x80, fx3_audio::HDMA_BASE) == 0,
                 "unavailable-source audio window exposed parallel ROM data");
    test_require(inject_read_word(0x40, fx3_audio::HDMA_BASE, true) == 0,
                 "FX3 audio window was decoded outside low cartridge banks");
}

static void test_dma_bridges() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    test_require(sdk_test::next_dma == 2, "native read path must not claim a DMA bridge");

    const volatile void* address_source = &pio0->rxf[WRITE_ADDRESS_SM];
    volatile void* capture_sink = &pio1->txf[WRITE_CAPTURE_SM];
    bool found_address_bridge = false;
    bool found_read_bridge = false;
    for (unsigned channel = 0; channel < sdk_test::next_dma; ++channel) {
        const auto& dma = sdk_test::dma[channel];
        if (dma.read_addr == address_source && dma.write_addr == capture_sink && dma.running)
            found_address_bridge = true;
        if (dma.read_addr == &pio2->rxf[READ_SM])
            found_read_bridge = true;
    }
    test_require(found_address_bridge,
                 "raw GPIO8-GPIO31 address DMA bridge is missing or reversed");
    test_require(!found_read_bridge, "native ROM still depends on read control DMA");
}

// Observe backend access order when both PIO requests are already pending.
static uint32_t access_order = 0;
static uint8_t priority_test_read(void* context, uint32_t addr) {
    access_order = access_order * 10u + 1u;
    return test_ram_read(context, addr);
}
static void priority_test_write(void* context, uint32_t addr, uint8_t value) {
    access_order = access_order * 10u + 2u;
    test_ram_write(context, addr, value);
}

static void test_priority_poll_order() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    FxBackend backend = make_test_backend(memory);
    backend.ram_read = priority_test_read;
    backend.ram_write = priority_test_write;
    fx_sync_init(fx, backend);

    const auto pending = [&](uint16_t write_addr, uint16_t read_addr) {
        access_order = 0;
        sdk_test::set_pio_rx(PIO1_INDEX, WRITE_CAPTURE_SM, capture_word(0x70, write_addr, 0x5A));
        sdk_test::set_pio_interrupt(PIO1_INDEX, 1);
        put_address_on_bus(0x70, read_addr);
        sdk_test::set_gpio_level(SNES_I_SRAM_SEL_N_PIN, false);
        sdk_test::set_pio_interrupt(PIO2_INDEX, 0);
        snes_pio_priority_poll();
        test_require(!sdk_test::pio[PIO1_INDEX].interrupts[1] &&
                     !sdk_test::pio[PIO2_INDEX].interrupts[0],
                     "priority polling left a captured transaction pending");
        return snes_unpack_data_raw(static_cast<uint8_t>(sdk_test::pio[PIO2_INDEX].tx[READ_SM] >> 1));
    };

    test_require(pending(0x1234, 0x1234) == 0x5A && access_order == 21,
                 "same-address SRAM read did not observe its pending write");
    memory.ram[0x3444] = 0xC3;
    test_require(pending(0x2222, 0x3444) == 0xC3 && access_order == 12 &&
                 memory.ram[0x2222] == 0x5A,
                 "priority SRAM read waited for an unrelated pending write");
}

static std::atomic<uint8_t> direct_test_ram[128u * 1024u] {};
static uint8_t direct_backend_read(void*, uint32_t) {
    test_require(false, "native direct SRAM read called the backend");
    return 0xFF;
}
static void direct_backend_write(void*, uint32_t offset, uint8_t value) {
    direct_test_ram[offset].store(value, std::memory_order_relaxed);
}

static void test_direct_sram_fast_path() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    FxBackend backend = make_test_backend(memory);
    backend.ram_read = direct_backend_read;
    backend.ram_write = direct_backend_write;
    fx_sync_init(fx, backend);
    snes_pio_bind_ram(direct_test_ram, sizeof(direct_test_ram));
    // Every routed address line participates; both SRAM banks and all bytes are tested.
    for (uint32_t i = 0; i < 0x20000u; ++i)
        direct_test_ram[i].store(static_cast<uint8_t>(i ^ (i >> 8) ^ (i >> 16)), std::memory_order_relaxed);
    for (uint32_t i = 0; i < 0x20000u; ++i) {
        const uint32_t response = inject_read_word(static_cast<uint8_t>(0x70u | (i >> 16)),
                                                    static_cast<uint16_t>(i));
        const uint8_t expected = static_cast<uint8_t>(i ^ (i >> 8) ^ (i >> 16));
        test_require(response == (1u | (static_cast<uint32_t>(snes_pack_data_raw(expected)) << 1) |
                                    (0xFFu << 9)), "native response table or SRAM lookup mismatch");
    }
    sdk_test::set_pio_rx(PIO1_INDEX, WRITE_CAPTURE_SM, capture_word(0x71, 0xBEEF, 0x7C));
    sdk_test::set_pio_interrupt(PIO1_INDEX, 1);
    test_require(inject_read(0x71, 0xBEEF) == 0x7C &&
                 direct_test_ram[0x1BEEFu].load(std::memory_order_relaxed) == 0x7C,
                 "direct SRAM missed a matching pending write");
    snes_pio_set_rom_map(SnesRomMap::Fx3, 8u * 1024u);
    direct_test_ram[0x1234].store(0x6A, std::memory_order_relaxed);
    test_require(inject_read(0x71, 0xF234) == 0x6A, "direct SRAM did not honor declared mirroring");
    snes_pio_bind_ram(nullptr, 0);
}

static void test_native_address_filter() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    for (uint32_t bank = 0; bank < 256; ++bank) {
        for (const uint16_t addr : {uint16_t{0}, uint16_t{0x3000}, uint16_t{0x5FFF},
                                   uint16_t{0x6000}, uint16_t{0x6FFF}, uint16_t{0x7000},
                                   uint16_t{0x7300}, uint16_t{0x7FFF}, uint16_t{0x8000}}) {
            const bool expected = bank == 0x70u || bank == 0x71u ||
                (!(bank & 0x40u) && addr >= 0x6000u && addr <= 0x7FFFu);
            test_require(bool(inject_read_word(static_cast<uint8_t>(bank), addr) & 1u) == expected,
                         "native raw filter selected the wrong CPU address");
        }
    }
}

static void test_priority_map_fallback() {
    TestMemory memory{};
    SuperFx fx;
    sdk_test::reset_hardware();
    const auto backend = make_test_backend(memory);
    fx.init(fx3_config, backend);
    fx_sync_init(fx, backend);
    snes_bus_init();
    snes_pio_set_rom_map(SnesRomMap::ExLoRom);
    sdk_test::set_gpio_level(SNES_PRES_PIN, SNES_PRES_ACTIVE_LEVEL);
    test_require(!snes_bus_start(fx) && sdk_test::next_dma == 3,
                 "extended LoROM was incorrectly routed using native SRAM decode");
}

static void test_priority_read_deadline() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);

    // A late acknowledgement of an unrelated system read must not drive data.
    (void)inject_read_word(0x7E, 0x1000);
    sdk_test::set_pio_interrupt(PIO2_INDEX, 1);
    sdk_test::trigger_irq(sdk_test::pio_irq_num(PIO2_INDEX));
    test_require(!snes_pio_read_deadline_fault() &&
                 sdk_test::pio[PIO2_INDEX].tx[READ_SM] == 0,
                 "unselected late read was not discarded");

    memory.ram[0x4321] = 0xA5;
    test_require(inject_read(0x70, 0x4321) == 0xA5, "native SRAM read returned the wrong byte");
    sdk_test::set_pio_interrupt(PIO2_INDEX, 1);
    sdk_test::trigger_irq(sdk_test::pio_irq_num(PIO2_INDEX));
    test_require(snes_pio_read_deadline_fault() &&
                 sdk_test::pio[PIO2_INDEX].tx[READ_SM] == 0 &&
                 !sdk_test::gpio_level[SNES_O_RESET_N_PIN],
                 "selected late read did not latch a deadline fault and discard data");
    snes_bus_service();
    test_require(snes_bus_fault_reason() && std::strstr(snes_bus_fault_reason(), "missed its bus cycle"),
                 "read deadline fault did not reach startup diagnostics");
}

static void test_fx3_never_steals_parallel_rom_bus() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);

    const uint32_t ce_before = sdk_test::gpio_low_count[SNES_ROM_CE_N_PIN];
    test_require(snes_rom_read(nullptr, 0x123456) == 0xFF,
                 "FX3 unexpectedly used the parallel-ROM callback");
    test_require(sdk_test::gpio_low_count[SNES_ROM_CE_N_PIN] == ce_before,
                 "FX3 callback asserted the single ROM_CE# output");
    require_control_word(SNES_CONTROL_CONSOLE_IDLE,
                         "FX3 callback disturbed the listening control state");
}

static void test_legacy_physical_rom_transaction() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx2_config);

    constexpr uint32_t address = 0x923456;
    constexpr uint8_t expected = 0xA6;
    sdk_test::set_gpio_mask(SNES_DATA_MASK, snes_data_to_gpio(expected));
    const uint32_t ce_before = sdk_test::gpio_low_count[SNES_ROM_CE_N_PIN];
    const uint32_t rd_before = sdk_test::gpio_low_count[SNES_ROM_RD_N_PIN];
    const uint32_t wr_before = sdk_test::gpio_low_count[SNES_ROM_WR_N_PIN];

    sdk_test::tight_loop_hook = snes_bus_service;
    const uint8_t actual = snes_rom_read(nullptr, address);
    sdk_test::tight_loop_hook = nullptr;

    test_require(actual == expected, "legacy private ROM read sampled the wrong routed data byte");
    test_require(sdk_test::gpio_low_count[SNES_ROM_CE_N_PIN] == ce_before + 1,
                 "legacy private ROM read did not assert the single ROM_CE# pin");
    test_require(sdk_test::gpio_low_count[SNES_ROM_RD_N_PIN] == rd_before + 1,
                 "legacy private ROM read did not assert ROM RD# on GPIO1");
    test_require(sdk_test::gpio_low_count[SNES_ROM_WR_N_PIN] == wr_before,
                 "legacy private ROM read incorrectly asserted ROM WR#");
    test_require(sdk_test::busy_wait_cycles != 0,
                 "legacy private ROM read skipped setup/access/hold timing");
    test_require((sdk_test::gpio_snapshot() & SNES_ADDR_MASK) == snes_address_to_gpio(address),
                 "legacy private ROM read drove the wrong routed address");
    for (unsigned pin = SNES_ADDR_RAW_BASE;
         pin < SNES_ADDR_RAW_BASE + SNES_ADDR_RAW_COUNT; ++pin) {
        test_require(!sdk_test::gpio_dir[pin],
                     "legacy private ROM read did not release an address pin");
    }
    require_control_word(SNES_CONTROL_CONSOLE_IDLE,
                         "legacy private ROM read did not restore listening controls");
    require_translated_strobes_input("legacy private ROM read drove /I_RD or /I_WR");
}

static void test_pause_resume_safety() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);

    snes_pio_pause();
    test_require(!sdk_test::pio[PIO0_INDEX].enabled[CONTROL_SM] &&
                     !sdk_test::pio[PIO0_INDEX].enabled[WRITE_ADDRESS_SM] &&
                     !sdk_test::pio[PIO1_INDEX].enabled[WRITE_TRIGGER_SM] &&
                     !sdk_test::pio[PIO1_INDEX].enabled[WRITE_CAPTURE_SM] &&
                     sdk_test::pio[PIO1_INDEX].enabled[RESET_SM] &&
                     !sdk_test::pio[PIO2_INDEX].enabled[READ_SM],
                 "PIO pause left a transaction state machine enabled");
    require_control_word(SNES_CONTROL_BUS_ISOLATED,
                         "PIO pause did not isolate address/data and disable ROM");
    require_translated_strobes_input("PIO pause drove /I_RD or /I_WR");

    snes_pio_resume();
    require_control_word(SNES_CONTROL_CONSOLE_IDLE,
                         "PIO resume did not restore the listening state");
    test_require(sdk_test::pio[PIO0_INDEX].enabled[CONTROL_SM] &&
                     sdk_test::pio[PIO1_INDEX].enabled[WRITE_CAPTURE_SM] &&
                     sdk_test::pio[PIO2_INDEX].enabled[READ_SM],
                 "PIO resume did not restart transaction state machines");
}

static void require_reset_ownership() {
    if (sdk_test::gpio_dir[SNES_I_RESET_N_PIN]) {
        test_require(sdk_test::gpio_level[SNES_CONTROL_OE_N_PIN] &&
                     sdk_test::gpio_dir[SNES_CONTROL_OE_N_PIN],
                     "/I_RST drove against an enabled or undriven control translator");

    }
}

static void settle_presence() {
    snes_bus_service();
    sdk_test::busy_wait_cycles += 5000u * 150u;
    fx_sync_core1_service();
    snes_bus_service();
}

static void test_usb_first_reset() {
    TestMemory memory{};
    SuperFx fx;
    sdk_test::reset_hardware();
    const FxBackend backend = make_test_backend(memory);
    fx.init(fx3_config, backend);
    fx_sync_init(fx, backend);
    sdk_test::gpio_change_hook = require_reset_ownership;

    snes_bus_init();
    test_require(sdk_test::gpio_low_count[SNES_I_RESET_N_PIN] == 1 &&
                     sdk_test::gpio_dir[SNES_I_RESET_N_PIN] &&
                     sdk_test::gpio_level[SNES_I_RESET_N_PIN],
                 "boot did not pulse and actively release NOR reset");
    const auto oe_low_count = sdk_test::gpio_low_count[SNES_CONTROL_OE_N_PIN];
    snes_pio_set_rom_map(SnesRomMap::Fx3Physical);
    test_require(snes_bus_start(fx) == nullptr, "USB-first bus startup failed");
    test_require(snes_bus_usb_mode(), "USB-first startup did not enter USB mode");
    test_require(sdk_test::gpio_low_count[SNES_CONTROL_OE_N_PIN] == oe_low_count,
                 "USB-first startup briefly enabled the control translator");
    test_require(sdk_test::gpio_low_count[SNES_I_RESET_N_PIN] == 2 &&
                     !sdk_test::gpio_level[SNES_O_RESET_N_PIN] &&
                     sdk_test::gpio_dir[SNES_I_RESET_N_PIN] &&
                     sdk_test::gpio_level[SNES_I_RESET_N_PIN],
                 "USB-first startup failed to isolate NOR and hold console reset");

    sdk_test::set_gpio_level(SNES_PRES_PIN, SNES_PRES_ACTIVE_LEVEL);
    settle_presence();
    require_control_word(SNES_CONTROL_CONSOLE_IDLE,
                         "USB-first console reconnect failed");
    test_require(!sdk_test::gpio_dir[SNES_I_RESET_N_PIN],
                 "USB-first console reconnect retained local reset drive");
    sdk_test::gpio_change_hook = nullptr;
}

static void test_console_presence_and_local_reset() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);

    sdk_test::gpio_change_hook = require_reset_ownership;
    const auto boot = snes_bus_nor_reset_timing();
    test_require(boot.guard_us == 50 && boot.released_us - boot.asserted_us >= 1 &&
                     boot.ready_us - boot.asserted_us >= 51 &&
                     boot.ready_us - boot.released_us >= 2 && boot.wait_us <= 50,
                 "boot NOR reset did not use the short datasheet guard");

    sdk_test::set_gpio_level(SNES_PRES_PIN, !SNES_PRES_ACTIVE_LEVEL);
    settle_presence();
    const auto usb = snes_bus_nor_reset_timing();
    test_require(usb.guard_us == 1000 && usb.released_us - usb.asserted_us >= 1 &&
                     usb.ready_us - usb.asserted_us >= 1001 &&
                     usb.ready_us - usb.released_us >= 2 && usb.wait_us <= 1000,
                 "standalone NOR reset did not enforce its longer recovery guard");
    test_require(snes_bus_usb_mode(),
                 "deasserted SNES_PRES did not select USB mode");
    require_control_word(SNES_CONTROL_STANDALONE,
                         "console removal did not disable C_OE#/A_OE#/D_OE# and ROM strobes");
    test_require(sdk_test::gpio_dir[SNES_I_RESET_N_PIN] &&
                     sdk_test::gpio_level[SNES_I_RESET_N_PIN] &&
                     sdk_test::gpio_dir[SNES_O_RESET_N_PIN] &&
                     !sdk_test::gpio_level[SNES_O_RESET_N_PIN] &&
                     !sdk_test::gpio_dir[SNES_PRES_PIN] &&
                     !sdk_test::gpio_pullup[SNES_PRES_PIN] &&
                     sdk_test::gpio_dir[SNES_SD_CS_N_PIN] &&
                     sdk_test::gpio_level[SNES_SD_CS_N_PIN],
                 "Presence/SD/reset pins did not retain their isolated directions");
    require_translated_strobes_input("standalone mode drove /I_RD or /I_WR");
    test_require(!sdk_test::pio[PIO1_INDEX].enabled[RESET_SM] &&
                     !sdk_test::pio[PIO2_INDEX].enabled[READ_SM],
                 "standalone mode left PIO console watchers running");

    const uint64_t before_reconnect = sdk_test::busy_wait_cycles;
    sdk_test::set_gpio_level(SNES_PRES_PIN, SNES_PRES_ACTIVE_LEVEL);
    settle_presence();
    test_require(sdk_test::busy_wait_cycles >= before_reconnect + 5000u * 150u,
                 "console reconnect skipped presence qualification");
    test_require(!snes_bus_usb_mode(),
                 "asserted SNES_PRES did not select SNES mode");
    require_control_word(SNES_CONTROL_CONSOLE_IDLE,
                         "console reconnect did not restore translator listening state");
    test_require(!sdk_test::gpio_dir[SNES_I_RESET_N_PIN],
                 "console reconnect enabled C_OE# before releasing local I_RST#");
    require_translated_strobes_input("console reconnect drove /I_RD or /I_WR");
    sdk_test::gpio_change_hook = nullptr;
}

static void test_presence_interlock() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    sdk_test::set_gpio_level(SNES_PRES_PIN, false);
    snes_bus_service();
    test_require(!snes_bus_console_mode() && !snes_bus_usb_mode() &&
                 !sdk_test::gpio_level[SNES_O_RESET_N_PIN],
                 "power loss did not immediately revoke both owners");
    sdk_test::set_gpio_level(SNES_PRES_PIN, true);
    settle_presence();
    test_require(snes_bus_console_mode(), "presence bounce did not recover console");
    sdk_test::set_gpio_level(SNES_PRES_PIN, false);
    settle_presence();
    test_require(snes_bus_usb_mode(), "qualified power loss did not allow USB");
    snes_bus_set_console_allowed(false);
    sdk_test::set_gpio_level(SNES_PRES_PIN, true);
    settle_presence();
    test_require(!snes_bus_console_mode() && !snes_bus_usb_mode() &&
                 !sdk_test::gpio_level[SNES_O_RESET_N_PIN] &&
                 !sdk_test::pio[PIO2_INDEX].enabled[READ_SM],
                 "incomplete installation released console reset");
    sdk_test::set_gpio_level(SNES_PRES_PIN, false);
    settle_presence();
    test_require(snes_bus_usb_mode(), "interrupted upload could not be recovered");
    snes_bus_set_console_allowed(true);
    sdk_test::set_gpio_level(SNES_PRES_PIN, true);
    settle_presence();
    test_require(snes_bus_console_mode() && sdk_test::gpio_level[SNES_O_RESET_N_PIN],
                 "verified installation did not release console");
}

static void test_legacy_power_loss() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx2_config);
    sdk_test::set_gpio_level(SNES_I_CART_N_PIN, false);
    sdk_test::tight_loop_hook = [] {
        sdk_test::set_gpio_level(SNES_PRES_PIN, false);
        snes_bus_service();
    };
    test_require(snes_rom_read(nullptr, 0x1234) == 0xFF,
                 "power loss did not cancel pending legacy read");
    sdk_test::tight_loop_hook = nullptr;
    settle_presence();
    test_require(snes_bus_usb_mode(), "pending legacy read blocked standalone transition");
    sdk_test::set_gpio_level(SNES_PRES_PIN, true);
    sdk_test::set_gpio_level(SNES_I_CART_N_PIN, true);
    settle_presence();
    sdk_test::tight_loop_hook = snes_bus_service;
    sdk_test::busy_wait_hook = [] {
        sdk_test::busy_wait_hook = nullptr;
        sdk_test::set_gpio_level(SNES_PRES_PIN, false);
        snes_bus_service();
        test_require(sdk_test::gpio_dir[SNES_A0_PIN],
                     "mode handoff stole pins during a granted read");
    };
    (void)snes_rom_read(nullptr, 0x1234);
    sdk_test::tight_loop_hook = nullptr;
    settle_presence();
    test_require(snes_bus_usb_mode(), "granted legacy read blocked standalone transition");
}

static void test_queue_overflow_fault() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    inject_write(0x00, 0x703A, 0x18);
    inject_write(0x00, 0x701E, 0);
    inject_write(0x00, 0x701F, 0);
    test_require(fx.running(), "overflow setup did not start guest");
    for (unsigned i = 0; i < 256; ++i)
        inject_write(0x00, 0x7038, 0x55);
    test_require(snes_pio_queue_fault() && !sdk_test::gpio_level[SNES_O_RESET_N_PIN],
                 "full command queue failed to hold reset");
    snes_bus_service();
    test_require(snes_bus_fault_reason() && !snes_bus_console_mode(),
                 "full command queue failed to latch runtime fault");
}

static void test_runtime_resume_failure() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    sdk_test::set_gpio_level(SNES_PRES_PIN, false);
    settle_presence();
    sdk_test::pio[PIO0_INDEX].fail_sm_init = true;
    sdk_test::set_gpio_level(SNES_PRES_PIN, true);
    settle_presence();
    test_require(snes_bus_fault_reason() && !snes_bus_console_mode() &&
                 !sdk_test::gpio_level[SNES_O_RESET_N_PIN],
                 "runtime PIO failure did not isolate console");
    sdk_test::set_gpio_level(SNES_PRES_PIN, false);
    test_require(snes_bus_fault_usb_mode() && !snes_bus_usb_mode(),
                 "runtime PIO failure did not permit diagnostic media");
}

static void test_startup_resource_failure() {
    for (unsigned failure = 0; failure < 5; ++failure) {
        TestMemory memory{};
        SuperFx fx;
        sdk_test::reset_hardware();
        const FxBackend backend = make_test_backend(memory);
        fx.init(fx3_config, backend);
        fx_sync_init(fx, backend);
        snes_bus_init();
        sdk_test::set_gpio_level(SNES_PRES_PIN, !SNES_PRES_ACTIVE_LEVEL);
        const char* expected = nullptr;
        switch (failure) {
        case 0: sdk_test::pio[PIO0_INDEX].fail_gpio_base = true; expected = "GPIO windows"; break;
        case 1: sdk_test::pio[PIO0_INDEX].next_sm = sdk_test::SM_COUNT; expected = "claim SNES PIO"; break;
        case 2: sdk_test::pio[PIO0_INDEX].next_offset = 32; expected = "load "; break;
        case 3: sdk_test::pio[PIO0_INDEX].fail_sm_init = true; expected = "initialize PIO"; break;
        case 4: sdk_test::next_dma = sdk_test::DMA_COUNT; expected = "DMA"; break;
        }
        const char* error = snes_bus_start(fx);
        test_require(error && expected && std::strstr(error, expected),
                     "startup resource failure did not return a specific reason");
        test_require(!snes_bus_usb_mode() && snes_bus_fault_usb_mode(),
                     "failed bus startup exposed normal programming permission");
        require_control_word(SNES_CONTROL_STANDALONE,
                             "failed bus startup did not keep the cartridge isolated");
        for (const auto& pio : sdk_test::pio)
            for (bool enabled : pio.enabled)
                test_require(!enabled, "startup failure left a PIO machine enabled");
        sdk_test::set_gpio_level(SNES_PRES_PIN, SNES_PRES_ACTIVE_LEVEL);
        test_require(!snes_bus_fault_usb_mode(),
                     "diagnostic access remained enabled with SNES present");
    }
}

static void test_nor_reset_elapsed_time() {
    TestMemory memory{};
    SuperFx fx;
    sdk_test::reset_hardware();
    const FxBackend backend = make_test_backend(memory);
    fx.init(fx3_config, backend);
    fx_sync_init(fx, backend);

    // Simulate an already-running RP2350 and work while reset is asserted.
    sdk_test::busy_wait_cycles = 5000u * 150u;
    sdk_test::busy_wait_hook = [] {
        if (sdk_test::gpio_dir[SNES_I_RESET_N_PIN] &&
            !sdk_test::gpio_level[SNES_I_RESET_N_PIN]) {
            sdk_test::busy_wait_cycles += 100u * 150u;
            sdk_test::busy_wait_hook = nullptr;
        }
    };
    snes_bus_init();
    const auto boot = snes_bus_nor_reset_timing();
    test_require(boot.bus_init_us == 5000 && boot.released_us - boot.asserted_us >= 101 &&
                     boot.wait_us == 2 && boot.ready_us - boot.released_us >= 2,
                 "boot guard waited again for time already elapsed");

    snes_pio_set_rom_map(SnesRomMap::Fx3Physical);
    sdk_test::set_gpio_level(SNES_PRES_PIN, SNES_PRES_ACTIVE_LEVEL);
    test_require(snes_bus_start(fx) == nullptr, "SNES bus initialization failed");
    sdk_test::busy_wait_hook = [] {
        if (sdk_test::gpio_dir[SNES_I_RESET_N_PIN] &&
            !sdk_test::gpio_level[SNES_I_RESET_N_PIN]) {
            sdk_test::busy_wait_cycles += 1200u * 150u;
            sdk_test::busy_wait_hook = nullptr;
        }
    };
    sdk_test::set_gpio_level(SNES_PRES_PIN, !SNES_PRES_ACTIVE_LEVEL);
    settle_presence();
    const auto usb = snes_bus_nor_reset_timing();
    test_require(usb.guard_us == 1000 && usb.released_us - usb.asserted_us >= 1201 &&
                     usb.wait_us == 2 && usb.ready_us - usb.released_us >= 2,
                 "USB guard waited again for time already elapsed");
}

static void test_pio_reset_reaches_core1() {
    TestMemory memory{};
    memory.rom[0] = 0x01;
    SuperFx fx;
    init_bus(fx, memory, fx3_config);

    inject_write(0x00, 0x703A, 0x18);
    inject_write(0x00, 0x701E, 0x00);
    inject_write(0x00, 0x701F, 0x00);
    test_require(fx.running(), "PIO start sequence did not start FX3");

    sdk_test::set_pio_interrupt(PIO1_INDEX, 2);
    sdk_test::trigger_irq(sdk_test::pio_irq_num(PIO1_INDEX));
    test_require(snes_pio_reset_pending(), "PIO reset IRQ did not latch a reset request");
    snes_bus_service();
    test_require(!snes_pio_reset_pending(), "bus service did not accept the latched reset");
    test_require(fx_sync_core1_service(), "core 1 did not service the queued PIO reset");
    test_require(!fx.running() && fx.state().r[15] == 0,
                 "PIO reset did not propagate to the core");
    test_require(sdk_test::gpio_level[SNES_O_IRQ_N_PIN],
                 "reset completion left /O_IRQ asserted");
}

static void test_post_reset_write_cannot_overtake_reset() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    sdk_test::set_pio_interrupt(PIO1_INDEX, 2);
    sdk_test::trigger_irq(sdk_test::pio_irq_num(PIO1_INDEX));
    inject_write(0x00, 0x7038, 0x55);
    snes_bus_service();
    fx_sync_core1_service();
    test_require(fx.state().screen_base == 0x55,
                 "post-reset register write overtook reset and was lost");
}

static void test_o_irq_output() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    snes_irq_write(nullptr, true);
    test_require(!sdk_test::gpio_level[SNES_O_IRQ_N_PIN],
                 "assert request did not drive /O_IRQ low");
    snes_irq_write(nullptr, false);
    test_require(sdk_test::gpio_level[SNES_O_IRQ_N_PIN],
                 "release request did not drive /O_IRQ high");
    snes_busy_irq_write(nullptr, true);
    snes_irq_write(nullptr, false);
    test_require(!sdk_test::gpio_level[SNES_O_IRQ_N_PIN], "core acknowledgement cleared storage busy");
    snes_irq_write(nullptr, true);
    snes_busy_irq_write(nullptr, false);
    test_require(!sdk_test::gpio_level[SNES_O_IRQ_N_PIN], "storage completion cleared core IRQ");
    snes_irq_write(nullptr, false);
    test_require(sdk_test::gpio_level[SNES_O_IRQ_N_PIN], "last IRQ owner did not release pin");
}

static void test_extended_page_reachability() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    for (auto map : {SnesRomMap::ExLoRom, SnesRomMap::ExHiRom}) {
        snes_pio_set_rom_map(map);
        bool mapped[2048]{};
        bool readable[2048]{};
        for (uint32_t address = 0; address < 16u * 1024u * 1024u; address += 4096u) {
            uint32_t source = 0;
            if (!snes_rom_source_offset({map, 8u * 1024u * 1024u, 0}, address, source))
                continue;
            mapped[source / 4096u] = true;
            if (inject_read_word(static_cast<uint8_t>(address >> 16),
                                  static_cast<uint16_t>(address), true) == 0)
                readable[source / 4096u] = true;
        }
        for (unsigned page = 0; page < 2048; ++page)
            test_require(!mapped[page] || readable[page], "mapped extended source page has no readable alias");
    }
}

static void test_canonical_fx3_overlay() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    snes_pio_set_rom_map(SnesRomMap::Fx3);
    for (uint8_t bank : {uint8_t{0x70}, uint8_t{0x71}}) {
        inject_write(bank, 0xA123, 0x5A);
        test_require(inject_read(bank, 0xA123) == 0x5A &&
                         inject_read_word(bank, 0xA123, true) != 0,
                     "canonical FX3 ROM displaced SRAM overlay");
    }
    for (uint8_t bank : {uint8_t{0xC0}, uint8_t{0xE0}, uint8_t{0xF0}, uint8_t{0xFF}})
        test_require(inject_read_word(bank, 0xA123, true) == 0,
                     "canonical FX3 upper CPU ROM window is not accessible");
    test_require(inject_read(0, 0x703B) == 0x52, "canonical FX3 register layout changed");
}

static void test_nor_only_frontend() {
    TestMemory memory{};
    SuperFx fx;
    init_bus(fx, memory, fx3_config);
    const auto require_nor_only = [] {
        test_require(snes_bus_console_mode() && sdk_test::gpio_level[SNES_O_RESET_N_PIN],
                     "NOR-only mode did not release console reset");
        require_control_word(SNES_CONTROL_NOR_IDLE, "NOR-only idle word incorrect");
        // The NOR-only configuration claims only its six state machines.
        test_require(sdk_test::pio[PIO0_INDEX].enabled == std::array<bool, 4>{true, true, true, false} &&
                         sdk_test::pio[PIO1_INDEX].enabled == std::array<bool, 4>{true, false, false, false} &&
                         sdk_test::pio[PIO2_INDEX].enabled == std::array<bool, 4>{true, true, false, false},
                     "NOR-only mode did not start only the NOR/reset state machines");
        test_require(!sdk_test::irq_enabled[sdk_test::pio_irq_num(PIO2_INDEX)] &&
                         !sdk_test::pio[PIO1_INDEX].irq0_source_enabled[1],
                     "NOR-only mode allowed a transaction IRQ");
        test_require(sdk_test::next_dma == 0, "NOR-only mode claimed DMA");
        for (const auto& channel : sdk_test::dma)
            test_require(!channel.running, "NOR-only mode started DMA");
        for (uint pin : std::array<uint, 3>{SNES_ROM_CE_N_PIN, SNES_ROM_RD_N_PIN, SNES_DATA_OE_N_PIN})
            test_require(sdk_test::gpio_function[pin] == 100 + PIO0_INDEX,
                         "NOR-only strobe is not under PIO0 control");
        for (uint pin : std::array<uint, 4>{SNES_ROM_WR_N_PIN, SNES_DATA_DIR_PIN, SNES_ADDR_OE_N_PIN, SNES_CONTROL_OE_N_PIN})
            test_require(sdk_test::gpio_function[pin] == GPIO_FUNC_SIO,
                         "NOR-only static control unexpectedly delegated to PIO");
        test_require(!sdk_test::pio[PIO2_INDEX].interrupts[4] && !sdk_test::pio[PIO2_INDEX].interrupts[5],
                     "NOR-only resume left stale selection or read flags");
        test_require(!snes_pio_sd_begin(), "NOR-only mode allowed live SD");
        require_translated_strobes_input("NOR-only mode drove console strobes");
    };
    require_nor_only();
    sdk_test::set_pio_interrupt(PIO2_INDEX, 4);
    sdk_test::set_pio_interrupt(PIO2_INDEX, 5);
    sdk_test::set_gpio_level(SNES_PRES_PIN, !SNES_PRES_ACTIVE_LEVEL);
    settle_presence();
    test_require(snes_bus_usb_mode(), "NOR-only mode did not enter standalone USB");
    require_control_word(SNES_CONTROL_STANDALONE, "NOR-only mode did not isolate bus");
    for (const auto& pio : sdk_test::pio)
        for (bool enabled : pio.enabled)
            test_require(!enabled, "NOR-only SM active during USB");
    test_require(!sdk_test::pio[PIO2_INDEX].interrupts[4] && !sdk_test::pio[PIO2_INDEX].interrupts[5],
                 "NOR-only stop left stale flags");
    for (const auto& channel : sdk_test::dma)
        test_require(!channel.running, "NOR-only DMA active during USB");
    sdk_test::set_gpio_level(SNES_PRES_PIN, SNES_PRES_ACTIVE_LEVEL);
    settle_presence();
    require_nor_only();
}


int main() {
    if (SUPERFX3_NOR_ONLY) {
        test_nor_only_frontend();
        std::puts("NOR-only bus integration: PASS");
        return 0;
    }
    test_routed_packers();
    test_fx3_frontend_round_trip();
    test_noncartridge_reads_do_not_drive();
    test_fx3_audio_host_window();
    test_dma_bridges();
    test_priority_read_deadline();
    test_priority_poll_order();
    test_direct_sram_fast_path();
    test_native_address_filter();
    test_priority_map_fallback();
    test_fx3_never_steals_parallel_rom_bus();
    test_legacy_physical_rom_transaction();
    test_pause_resume_safety();
    test_usb_first_reset();
    test_console_presence_and_local_reset();
    test_nor_reset_elapsed_time();
    test_presence_interlock();
    test_legacy_power_loss();
    test_queue_overflow_fault();
    test_runtime_resume_failure();
    test_startup_resource_failure();
    test_pio_reset_reaches_core1();
    test_post_reset_write_cannot_overtake_reset();
    test_o_irq_output();
    test_extended_page_reachability();
    test_canonical_fx3_overlay();
    std::puts("bus_integration_tests: PASS");
    return 0;
}
