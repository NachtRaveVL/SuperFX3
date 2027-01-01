#include <atomic>
#include <cstdio>
#include "pico.h"
#include "hardware/gpio.h"
#include "test_flash.h"
#include "test_support.h"
#include "../platform/rp2350/qspi_save.h"
#include "../storage/fx3_save_journal.h"

static constexpr unsigned PROGRAMS_PER_SAVE = fx3_save::PAYLOAD_SIZE / fx3_save::TRANSFER_SIZE + 1u;

static bool usb = false;

static unsigned pauses = 0, resumes = 0;
bool snes_bus_usb_mode() { return usb; }

bool snes_bus_console_mode() { return !usb; }
bool snes_bus_begin_reset_save() { ++pauses; return true; }
void snes_bus_end_reset_save() { ++resumes; }
static void check_mutation() { test_require(sdk_flash::safe, "QSPI mutation without core lockout"); }

int main() {
    static std::atomic<uint8_t> ram[fx3_save::PAYLOAD_SIZE]{};
    sdk_flash::bytes.fill(0xFF);
    sdk_flash::check_mutation = check_mutation;
    sdk_test::reset_hardware();
    sdk_test::set_gpio_level(SNES_PRES_PIN, SNES_PRES_ACTIVE_LEVEL);
    sdk_test::set_gpio_level(SNES_I_RESET_N_PIN, true);
    qspi_save_init(ram);
    if (SUPERFX3_NOR_ONLY) {
        ram[42].store(0xA5);
        qspi_save_set_enabled(true);
        test_require(qspi_save_now(nullptr), "disabled save returned failure");
        sdk_test::set_gpio_level(SNES_I_RESET_N_PIN, false);
        qspi_save_task();
        usb = true;
        qspi_save_task();
        test_require(!sdk_flash::programs && !pauses && !resumes,
                     "NOR-only bring-up changed the save journal");
        std::puts("NOR-only save protection: PASS");
        return 0;
    }
    ram[42].store(0xA5);
    qspi_save_task();
    test_require(!sdk_flash::programs, "live game was paused to save");
    sdk_test::set_gpio_level(SNES_I_RESET_N_PIN, false);
    qspi_save_task();
    test_require(qspi_save_last_ok() && sdk_flash::programs == PROGRAMS_PER_SAVE && pauses == resumes,
                 "reset did not commit and release resources");
    qspi_save_task();
    test_require(sdk_flash::programs == PROGRAMS_PER_SAVE, "held reset repeatedly wore flash");
    ram[42].store(0);
    qspi_save_init(ram);
    test_require(ram[42].load() == 0xA5, "boot restore failed");

    ram[42].store(0x99);
    sdk_flash::fail_enter = true;
    qspi_save_task();
    test_require(!qspi_save_last_ok() && pauses == resumes && sdk_flash::programs == PROGRAMS_PER_SAVE,
                 "flash-safety failure was not handled");
    sdk_flash::fail_enter = false;
    sdk_test::set_gpio_level(SNES_I_RESET_N_PIN, true);
    qspi_save_task();
    sdk_test::set_gpio_level(SNES_I_RESET_N_PIN, false);
    qspi_save_task();
    test_require(qspi_save_last_ok() && sdk_flash::programs == 2u * PROGRAMS_PER_SAVE, "save retry failed");

    ram[100].store(0x33);
    usb = true;
    sdk_test::set_gpio_level(SNES_PRES_PIN, !SNES_PRES_ACTIVE_LEVEL);
    qspi_save_task();
    test_require(qspi_save_last_ok() && sdk_flash::programs == 3u * PROGRAMS_PER_SAVE,
                 "USB-powered console disconnect did not save");
    ram[100].store(0);
    qspi_save_init(ram);
    test_require(ram[100].load() == 0x33, "disconnect save did not restore");

    const unsigned programs = sdk_flash::programs;
    ram[100].store(0x77);
    qspi_save_init(ram, false);
    test_require(ram[100].load() == 0x77 && qspi_save_now(nullptr) &&
                     sdk_flash::programs == programs,
                 "non-battery cartridge restored or committed SRAM");
    qspi_save_set_enabled(true);
    qspi_save_task();
    test_require(sdk_flash::programs == programs,
                 "enabling persistence treated the current USB state as an edge");
    std::puts("qspi_save_integration_tests: PASS");
}
