// platform_windows_test.cpp -- the opt-in machine settings of
// platform_extension.h, on the real bus, CP15 and scheduler: work RAM placed in
// 32 KiB windows per CPU, and an ARM9 at four times the bus clock.
//
// Built with NDS_BANKED_WRAM and NDS_ARM9_CLOCK_SHIFT=2 whatever the runner
// uses. The DS defaults are pinned by mem_timing_test and stay untouched.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <iterator>

#include "main_ram_geometry.h"
#include "native_ram.h"
#include "runtime_arm.h"
#include "state.h"

#if !defined(NDS_BANKED_WRAM) || NDS_ARM9_CLOCK_SHIFT != 2
#error "build this test with movable work RAM and the faster ARM9"
#endif

void nds_platform_map_banks(const int16_t (&windows)[2][512]);
extern "C" uint32_t runtime_mem_cycles_reference(uint32_t addr, uint32_t width, uint32_t sequential);

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
}
constexpr uint32_t window(uint32_t address) { return (address >> 15) & 511u; }
int16_t windows[2][512];
void on(NdsCpu cpu) { g_nds_active = cpu; }
}  // namespace

int main() {
    bus_init();
    cp15_reset();
    for (auto& cpu : windows) std::fill(std::begin(cpu), std::end(cpu), int16_t{-1});

    // With no block placed, the older mapping shows through on both CPUs.
    on(NDS_ARM7);
    bus_write_u32(0x03800010u, 0x11111111u);
    check(bus_read_u32(0x03810010u) == 0x11111111u, "ARM7 work RAM and its mirror");

    // One block seen by both CPUs at different places, one by the ARM9 alone.
    windows[NDS_ARM9][window(0x03740000u)] = 3;
    windows[NDS_ARM7][window(0x037C0000u)] = 3;
    windows[NDS_ARM9][window(0x03748000u)] = 23;
    const uint64_t mapping = g_busf_mapping_generation;
    nds_platform_map_banks(windows);
    check(g_busf_mapping_generation != mapping, "a move retires cached mappings");
    on(NDS_ARM9);
    bus_write_u32(0x03740020u, 0x22222222u);
    bus_write_u32(0x0374FFFCu, 0x33333333u);
    check(bus_read_u32_slow(0x03740020u) == 0x22222222u, "fast and slow paths agree");
    check(bus_read_u32(0x03747FFCu) == 0u, "blocks do not run into each other");
    check(bus_range_has_write_provenance(0x03740020u, 4), "a placed block records who wrote it");
    check(!bus_range_has_write_provenance(0x03740024u, 4), "and nothing else");
    check(bool(NdsNativeRam::page(0x0374F000u)), "a placed block can be read directly");
    on(NDS_ARM7);
    check(bus_read_u32(0x037C0020u) == 0x22222222u, "the other CPU sees the shared block");

    // Contents belong to the block, not to the place.
    windows[NDS_ARM9][window(0x03740000u)] = -1;
    windows[NDS_ARM9][window(0x03000000u)] = 3;
    nds_platform_map_banks(windows);
    on(NDS_ARM9);
    check(bus_read_u32(0x03000020u) == 0x22222222u, "a block keeps its contents when moved");
    windows[NDS_ARM9][window(0x03000000u)] = NDS_BANKED_WRAM;
    nds_platform_map_banks(windows);
    check(bus_read_u32(0x03000020u) != 0x22222222u, "a block past the end is not placed");

    // The bus costs twice as many clocks for an ARM9 twice as fast.
    for (const uint32_t address : {0x02000100u, 0x03000100u, 0x05000100u, 0x06800100u, 0x04000130u})
        for (const uint32_t width : {1u, 2u, 4u})
            for (const uint32_t sequential : {0u, 1u})
                check(runtime_mem_cycles(address, width, sequential) ==
                          runtime_mem_cycles_reference(address, width, sequential),
                      "inline and reference memory costs");
    check(runtime_mem_cycles(0x02000100u, 4, 0) == 36u, "main RAM word");
    check(runtime_mem_cycles(0x02000100u, 4, 1) == 8u, "main RAM word in a run");
    check(arm9_refill_cycles(0x02000100u) == 72u, "refill from main RAM");
    on(NDS_ARM7);
    check(runtime_mem_cycles(0x02000100u, 4, 0) == 9u, "the ARM7 is unchanged");
    std::printf("%s\n", failures ? "failed" : "ok");
    return failures ? 1 : 0;
}
