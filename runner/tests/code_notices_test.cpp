// code_notices_test.cpp -- every way guest memory changes reaches a page that
// is marked as holding bound code, and drops the deadline; an unmarked page
// stays silent. Real bus, CP15 and runtime.
#include "guest_pages.h"
#include "native_ram.h"
#include "savestate.h"
#include "state.h"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>

extern uint8_t g_test_wramcnt;

namespace {
int failures = 0;
void check(bool ok, const std::string& what) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
}

// A slice with a published deadline and no notice waiting.
void quiet() {
    nds_take_code_notices();
    nds_slice_begin(g_runtime_cycles + 1000000u);
    check(!runtime_should_yield() && g_nds_fast_limit, "a deadline is published");
}

constexpr uint32_t kMain = 0x02005000u, kData = 0x02009000u;

// `write` changes page `cell` and nothing else that is marked.
void raises(const std::string& what, const uint32_t* cell, const std::function<void()>& write,
            uint8_t marks = kNdsCodeBound) {
    nds_mark_code_page(cell, marks);
    quiet();
    write();
    const bool stops = (marks & kNdsCodeBound) != 0u;
    check(nds_code_notices_urgent() == stops, what + ": urgent");
    check((g_nds_fast_limit == 0u) == stops, what + ": deadline");
    const NdsCodeNotices taken = nds_take_code_notices();
    check(taken.written.size() == 1u && taken.written[0].cell == cell &&
          taken.written[0].marks == marks && !taken.remapped && !taken.replaced,
          what + ": names the page once");
    check(!nds_code_notices_urgent(), what + ": taken");
    nds_mark_code_page(cell, 0u);
}
void silent(const std::string& what, const std::function<void()>& write) {
    quiet();
    write();
    check(!nds_code_notices_urgent() && g_nds_fast_limit && nds_take_code_notices().written.empty(),
          what + " is silent");
}

void stores() {
    const uint32_t* main = bus_page_cell(9, kMain);
    for (uint32_t trace : {0u, 1u}) {   // inline and slow path of the same call
        g_runtime_deep_trace = trace;
        const std::string path = trace ? "slow bus " : "inline bus ";
        for (NdsCpu cpu : {NDS_ARM9, NDS_ARM7}) {
            g_nds_active = cpu;
            const std::string name = path + (cpu == NDS_ARM9 ? "ARM9 " : "ARM7 ");
            raises(name + "32", main, [] { bus_write_u32(kMain + 8u, 1u); });
            raises(name + "16", main, [] { bus_write_u16(kMain + 0xFFEu, 1u); });
            raises(name + "8", main, [] { bus_write_u8(kMain, 1u); });
            raises(name + "mirror", main, [] { bus_write_u32(kMain + 0x00C00000u, 1u); });
            raises(name + "twice", main, [] { bus_write_u8(kMain, 1u); bus_write_u8(kMain, 2u); });
            raises(name + "into the page", main, [] { bus_write_u32(kMain - 2u, 1u); });
            silent(name + "other page", [] { bus_write_u32(kMain + 0x1000u, 1u); });
        }
    }
    g_runtime_deep_trace = 0u;
    g_nds_active = NDS_ARM9;
    raises("JIT store callback", main, [] {
        NdsNativeRam::map<uint32_t>(kMain + 4u).write<uint32_t>(kMain + 4u, 5u);
    });
    // DMA and debugger pokes use the bus calls above; devices use these.
    raises("device 32", main, [] { bus_device_write32(7, kMain, 1u); });
    raises("device 16", main, [] { bus_device_write16(9, kMain, 1u); });
    check(g_nds_active == NDS_ARM9, "device writes restore the CPU");

    // Changed functions have no host frames: the write is noted, nothing stops.
    raises("page with changed functions only", main, [] { bus_write_u32(kMain, 1u); },
           kNdsCodeDifferent);
    raises("page with both", main, [] { bus_write_u32(kMain, 1u); },
           kNdsCodeBound | kNdsCodeDifferent);

    nds_mark_code_page(main, kNdsCodeBound);
    check(nds_page_protected(main), "a marked page is protected");
    nds_mark_code_page(main, 0u);
    check(nds_page_protected(main), "and stays so");
    silent("unmarked page", [] { bus_write_u32(kMain, 1u); });

    // Two pages by one write.
    const uint32_t* data = bus_page_cell(9, kData);
    nds_mark_code_page(data, kNdsCodeBound);
    nds_mark_code_page(data + 1, kNdsCodeBound);
    quiet();
    bus_write_u32(kData + 0xFFEu, 1u);
    check(nds_take_code_notices().written.size() == 2u, "both pages of a crossing write");
    nds_mark_code_page(data, 0u);
    nds_mark_code_page(data + 1, 0u);
}

void mods() {
    const struct { const char* region; int cpu; uint32_t address; } regions[] = {
        {"mainram", 9, kMain}, {"wramshared", 9, 0x03001000u}, {"wram7", 7, 0x03801000u},
        {"itcm", 9, 0x00001000u}, {"dtcm", 9, 0x027C1000u},
    };
    const uint8_t bytes[3] = {1u, 2u, 3u};
    for (const auto& r : regions) {
        const uint32_t* cell = bus_page_cell(r.cpu, r.address);
        const char* name = nullptr;
        uint32_t offset = 0u;
        check(cell && bus_mod_resolve_ram(r.cpu, r.address, 4u, &name, &offset) &&
              std::string(name) == r.region, std::string("region ") + r.region);
        raises(std::string("mod write to ") + r.region, cell,
               [&] { check(bus_mod_write_region(r.region, offset, bytes, 3u), "mod write"); });
        silent(std::string("mod write next to ") + r.region,
               [&] { check(bus_mod_write_region(r.region, offset - 0x10u, bytes, 3u), "mod write"); });
    }
}

// A write that does not say where: banks compiled before the page call, and mod
// writes to VRAM (vram.cpp, nds_video_mod_write_region).
void without_address() {
    const uint32_t* main = bus_page_cell(9, kMain);
    raises("write without an address", main, [&] {
        uint32_t offset = 0u;
        const NdsBusFastWin* window = nds_busf_classify(kMain, &offset);
        ++window->gen[offset >> 12];
        runtime_note_code_write();
    });
    nds_mark_code_page(main, kNdsCodeBound);
    silent("write without an address, elsewhere", [] { runtime_note_code_write(); });
    nds_mark_code_page(main, 0u);
}

void bios() {
    const uint8_t bytes[4] = {1u, 2u, 3u, 4u};
    const uint32_t* arm9 = bus_page_cell(9, 0xFFFF0000u);
    const uint32_t* arm7 = bus_page_cell(7, 0x00002000u);
    check(arm9 && arm7 && arm9 != arm7, "BIOS pages have cells");
    raises("bus_patch_arm9_bios", arm9, [&] { bus_patch_arm9_bios(0x20u, bytes, 4u); });
    raises("ARM9 BIOS load", arm9, [&] { bus_load_arm9_bios(bytes, 4u); });
    static const uint8_t image[0x4000] = {};
    raises("ARM7 BIOS load", arm7, [&] { bus_load_arm7_bios(image, sizeof(image)); });
    silent("unmarked BIOS", [&] { bus_patch_arm9_bios(0x20u, bytes, 4u); });
    check(bus_exec_page_generation(0xFFFF0000u) == 0u, "the BIOS still has no generation");
}

void remaps(bool tables) {
    const struct { const char* name; std::function<void()> move; } moves[] = {
        {"CP15 control", [] { runtime_coproc_write(15u, 0u, 1u, 0u, 0u, 0x00052078u); }},
        {"DTCM region", [] { runtime_coproc_write(15u, 0u, 9u, 1u, 0u, 0x027C000Au); }},
        {"ITCM region", [] { runtime_coproc_write(15u, 0u, 9u, 1u, 1u, 0x0000000Cu); }},
        {"WRAMCNT", [] { g_test_wramcnt ^= 1u; bus_fast_refresh(); }},
        {"CP15 state import", [] {
            NdsCp15SaveState state{};
            cp15_savestate_export(&state);
            cp15_savestate_import(state, nullptr);
        }},
    };
    for (const auto& m : moves) {
        const std::string name = std::string(m.name) + (tables ? " with tables" : " without tables");
        quiet();
        m.move();
        check(nds_code_notices_urgent() == tables, name + ": urgent");
        check((g_nds_fast_limit == 0u) == tables, name + ": deadline");
        check(nds_take_code_notices().remapped == tables, name + ": noted");
    }
}

void replaced() {
    NdsBusMemorySnapshot state;
    check(bus_savestate_export(&state), "export");
    const auto load = [&] { check(bus_savestate_import(state, nullptr), "import"); };
    const struct { const char* name; std::function<void()> replace; } ways[] = {
        {"savestate load", load}, {"bus_init", [] { bus_init(); }},
    };
    for (const auto& way : ways) {
        const std::string name = way.name;
        quiet();
        way.replace();
        check(!nds_take_code_notices().replaced, name + " with nothing marked");
        nds_mark_code_page(bus_page_cell(9, kMain), kNdsCodeBound);
        quiet();
        bus_write_u32(kMain, 1u);
        way.replace();
        check(nds_code_notices_urgent() && !g_nds_fast_limit, name + ": urgent");
        const NdsCodeNotices taken = nds_take_code_notices();
        check(taken.replaced && taken.written.empty() && !g_nds_code_pages, name + ": no mark left");
        silent("page after " + name, [] { bus_write_u32(kMain, 1u); });
    }
}
}  // namespace

int main() {
    bus_init();
    cp15_reset();
    runtime_init(nullptr);
    remaps(false);
    runtime_coproc_write(15u, 0u, 9u, 1u, 0u, 0x027C000Au);   // 16 KB DTCM
    runtime_coproc_write(15u, 0u, 9u, 1u, 1u, 0x0000000Cu);   // 32 KB ITCM
    runtime_coproc_write(15u, 0u, 1u, 0u, 0u, 0x00052078u);
    g_test_wramcnt = 0u;
    bus_fast_refresh();
    check(g_nds_code_pages == 0u, "nothing is marked at first");
    stores();
    mods();
    without_address();
    bios();
    nds_page_tables_refresh(NDS_ARM9);
    remaps(true);
    replaced();
    if (failures) return 1;
    std::puts("code_notices_test: all checks passed");
    return 0;
}
