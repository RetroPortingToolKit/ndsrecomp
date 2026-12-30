// The runner services the real mod runtime (mod_runtime.cpp) asks for. A
// data-only remix package has no memory plan, so none of them is reached; each
// one refuses, which would fail the activation loudly if that ever changed.
#include "io.h"
#include "state.h"

bool nds_io_mod_cartridge_read(uint32_t, uint8_t*, uint32_t) { return false; }
bool nds_io_mod_cartridge_write(uint32_t, const uint8_t*, uint32_t) { return false; }
bool nds_io_mod_firmware_read(uint32_t, uint8_t*, uint32_t) { return false; }
bool nds_io_mod_firmware_write(uint32_t, const uint8_t*, uint32_t) { return false; }
bool bus_get_region(const char*, BusRegion*) { return false; }
bool bus_mod_resolve_ram(int, uint32_t, uint32_t, const char**, uint32_t*) { return false; }
bool bus_mod_write_region(const char*, uint32_t, const uint8_t*, uint32_t) { return false; }
