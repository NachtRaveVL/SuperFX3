#include "../test_support.h"
#include "../../platform/rp2350/snes_bus.h"
#include "../../platform/rp2350/snes_pio.h"
#include "../../platform/rp2350/fx_sync.h"
#include "../../platform/rp2350/qspi_sd.h"

// Only linked into unit tests that deliberately omit physical hardware services.
// Fail immediately if a test unexpectedly attempts one of these operations.
void snes_irq_write(void*, bool) { test_fail("unexpected physical IRQ write"); }
bool snes_pio_sd_begin() { test_fail("unexpected live SD bus entry"); }
void snes_pio_sd_end() { test_fail("unexpected live SD bus exit"); }
bool fx_sync_core1_service() { test_fail("unexpected GSU service in isolated test"); }
void fx_sync_sd_drain_writes() { test_fail("unexpected deferred SD write drain"); }
QspiSdResult qspi_sd_exchange(const uint8_t*, uint8_t*, uint32_t, uint32_t, bool) {
    test_fail("unexpected physical SD exchange");
}
QspiSdResult qspi_sd_command(const uint8_t*, uint8_t*, uint32_t, uint8_t*, uint32_t, uint32_t) {
    test_fail("unexpected physical SD command");
}
