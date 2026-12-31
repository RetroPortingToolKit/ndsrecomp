// Devices the JIT asks beyond savestate_test_stubs.cpp. The guest
// code of the fixtures that link the real JIT touches none.
#include "io.h"
#include "profile_report.h"

#include <cstdint>

extern "C" uint32_t g_insn_hook_armed = 0u;
bool nds_io_read_is_current(uint32_t) { return false; }
bool nds_io_native_math_address(uint32_t, uint32_t) { return false; }
bool nds_io_native_math_read(uint32_t, uint32_t, uint64_t, uint32_t*) { return false; }
bool nds_io_native_math_write(uint32_t, uint32_t, uint32_t, uint64_t) { return false; }
bool nds_io_native_card_address(uint32_t, uint32_t) { return false; }
bool nds_io_native_card_read(uint32_t, uint32_t, uint64_t, uint32_t*) { return false; }
void nds_instruction_share_note_jit(int, uint64_t) {}
void nds_instruction_share_note_thumb_pairs(int, uint32_t) {}
