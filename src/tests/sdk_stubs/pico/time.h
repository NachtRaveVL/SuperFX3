#pragma once
#include <cstdint>
#include "../test_hardware.h"
#include "../hardware/clocks.h"
// Deterministic timer: elapsed cycles at the stubbed system clock.
inline uint64_t time_us_64() {
    return sdk_test::busy_wait_cycles / (clock_get_hz(clk_sys) / 1000000u);
}
