// guest_pages_test.cpp -- the per-CPU page tables of guest_pages.h against the
// real bus: every page of the 4 GB space, for each shared-WRAM mode and TCM
// placement, for both CPUs, whichever of them is active during the rebuild.
#include "guest_pages.h"

#include "io.h"
#include "main_ram_geometry.h"
#include "savestate.h"
#include "state.h"
#if defined(NDS_OFFLINE_ARM7)
#include "offline_arm7.h"
#include "offline_arm7_sound.h"
#endif

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern uint8_t g_test_wramcnt;

namespace {
int failures = 0;
std::string context;
void check(bool ok, const std::string& what) {
    if (ok) return;
    if (++failures <= 20) std::fprintf(stderr, "FAIL: %s: %s\n", context.c_str(), what.c_str());
}
std::string hex(uint32_t value) {
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08X", value);
    return text;
}

bool offline_selected = false;
constexpr NdsCpu kCpus[] = {NDS_ARM9, NDS_ARM7};
int bus_cpu(NdsCpu cpu) { return cpu == NDS_ARM7 ? 7 : 9; }
bool active_is(NdsCpu cpu) { return g_nds_active == cpu; }

// TCM placement through the CP15 state import, which accepts any window.
struct Tcm {
    const char* name;
    uint32_t itcm_size, dtcm_base, dtcm_size;
};
constexpr Tcm kTcm[] = {
    {"no TCM", 0u, 0u, 0u},
    {"usual", 0x02000000u, 0x027C0000u, 0x4000u},
    {"DTCM on the observed page", 0x8000u, 0x027E0000u, 0x4000u},
    {"DTCM outside RAM", 0x8000u, 0x0B000000u, 0x4000u},
    {"DTCM at the top", 0x8000u, 0xFFFF4000u, 0x4000u},
    {"DTCM larger than its RAM", 0x8000u, 0x02100000u, 0x10000u},
    {"parts of a page", 0x200u, 0x02001000u, 0x200u},
    {"inside a page", 0x8000u, 0x02008100u, 0x200u},
    {"DTCM over ITCM", 0x8000u, 0x00004000u, 0x4000u},
    {"DTCM over shared WRAM", 0x8000u, 0x03004000u, 0x4000u},
};
void place(const Tcm& tcm) {
    NdsCp15SaveState state{};
    cp15_savestate_export(&state);
    state.visible.itcm_enable = tcm.itcm_size != 0u;
    state.visible.itcm_size = tcm.itcm_size;
    state.visible.dtcm_enable = tcm.dtcm_size != 0u;
    state.visible.dtcm_base = tcm.dtcm_base;
    state.visible.dtcm_size = tcm.dtcm_size;
    std::string error;
    check(cp15_savestate_import(state, &error), "CP15 state accepted: " + error);
}

// Every word of every backing different from all others.
void fill() {
    uint32_t next = 0x10000000u;
    for (const char* name : {"mainram", "wram7", "wramshared", "itcm", "dtcm"}) {
        BusRegion region{};
        check(bus_get_region(name, &region), "region");
        auto* bytes = const_cast<uint8_t*>(region.ptr);
        for (uint32_t i = 0; i < region.len; i += 4u, ++next) std::memcpy(bytes + i, &next, 4u);
    }
}

template <class T> T slow_read(uint32_t address) {
    if constexpr (sizeof(T) == 1) return bus_read_u8_slow(address);
    else if constexpr (sizeof(T) == 2) return bus_read_u16_slow(address);
    else return bus_read_u32_slow(address);
}
template <class T> void slow_write(uint32_t address, T value) {
    if constexpr (sizeof(T) == 1) bus_write_u8_slow(address, value);
    else if constexpr (sizeof(T) == 2) bus_write_u16_slow(address, value);
    else bus_write_u32_slow(address, value);
}

template <class T> void read_hit(const uint8_t* page, uint32_t address) {
    for (uint32_t offset : {0u, 0x7F0u, 0x1000u - uint32_t(sizeof(T))}) {
        T value;
        std::memcpy(&value, page + offset, sizeof(T));
        check(value == slow_read<T>(address + offset), "read at " + hex(address + offset));
    }
}

struct Page {
    uint8_t data[0x1000], written[0x1000];
    uint32_t generation;
    void load(const NdsWritePage& page) {
        std::memcpy(data, page.data, sizeof(data));
        std::memcpy(written, page.written, sizeof(written));
        generation = *page.generation;
    }
    void store(const NdsWritePage& page) const {
        std::memcpy(page.data, data, sizeof(data));
        std::memcpy(page.written, written, sizeof(written));
        *page.generation = generation;
    }
    bool operator==(const Page& b) const { return std::memcmp(this, &b, sizeof(Page)) == 0; }
};

// The store of a generated body.
template <class T> void inline_store(const FnPage* mem, uint32_t address, T value) {
    const uintptr_t page = FN_WRITE_PAGE(address);
    check(FN_DIRECT(page, address, uint32_t(sizeof(T))), "a direct store");
    if constexpr (sizeof(T) == 1) FN_WR8(page, address, value);
    else if constexpr (sizeof(T) == 2) FN_WR16(page, address, value);
    else FN_WR32(page, address, value);
}
template <class T> void write_hit(const FnPage* mem, const NdsWritePage& page, uint32_t address, uint32_t offset,
                                  uint32_t generation) {
    static Page before, table, bus;
    before.load(page);
    *page.generation = generation;
    const T value = static_cast<T>(0x9173A5C9u);
    uint64_t epoch = g_coverage_write_epoch;
    inline_store<T>(mem, address + offset, value);
    const uint64_t table_epochs = g_coverage_write_epoch - epoch;
    table.load(page);
    before.store(page);
    *page.generation = generation;
    epoch = g_coverage_write_epoch;
    slow_write<T>(address + offset, value);
    bus.load(page);
    before.store(page);
    check(table == bus && table_epochs == g_coverage_write_epoch - epoch,
          "write at " + hex(address + offset));
}

// The tables have exactly the pages that are plain RAM from end to end.
void sweep(NdsCpu cpu, bool stores = true, uint32_t end = 1u << 20) {
    const FnPage* const mem = nds_page_table(cpu);
    uint32_t reads = 0u, writes = 0u;
    for (uint32_t index = 0u; index < end; ++index) {
        const uint32_t address = index << 12;
        const uint8_t* ram = nullptr;
        if (!bus_device_resolve_ram(bus_cpu(cpu), address, 0x1000u, &ram)) ram = nullptr;
        // ITCM wins over a DTCM window on top of it. NdsNativeRam::page does not
        // look that closely and leaves such a page to the bus.
        if (cpu == NDS_ARM9 && address < g_busf_itcm_limit &&
            address - g_busf_dtcm_base < g_busf_dtcm_limit) ram = nullptr;
        const uintptr_t host = ram ? reinterpret_cast<uintptr_t>(ram) - address : 0u;
        check(mem[index].read == host, "read entry " + hex(address));
        const NdsWritePage* page = NDS_WRITE_PAGES(mem)[index];
        check(mem[index].write == (page ? host : 0u), "write entry and its duties " + hex(address));
        const bool expected = !offline_selected && ram && address != 0x027E0000u &&
            !nds_page_protected(bus_page_cell(bus_cpu(cpu), address));
        check((page != nullptr) == expected, "write entry " + hex(address));
        if (ram) {
            ++reads;
            read_hit<uint8_t>(ram, address);
            read_hit<uint16_t>(ram, address);
            read_hit<uint32_t>(ram, address);
        }
        writes += page != nullptr;
        if (page && stores) {
            check(page->data == ram && page->generation == bus_page_cell(bus_cpu(cpu), address),
                  "page of " + hex(address));
            // All of the 16384 pages, one width and place each.
            if (index % 3u == 0u) write_hit<uint32_t>(mem, *page, address, 0xFFCu, 7u);
            else if (index % 3u == 1u) write_hit<uint16_t>(mem, *page, address, 0x802u, 0xFFFFFFFFu);
            else write_hit<uint8_t>(mem, *page, address, 0x001u, 0u);
        }
    }
    check(reads > 4000u && (offline_selected ? writes == 0u : writes > 4000u), "tables are in use");
    if (end == NDS_GUEST_PAGES) check(writes == nds_inline_store_pages(cpu), "write page count");
}
void refresh_and_sweep(NdsCpu cpu) {
    nds_page_tables_refresh(cpu);
    g_nds_active = cpu;
    sweep(cpu);
}
bool any_entry(NdsCpu cpu) {
    const FnPage* const mem = nds_page_table(cpu);
    for (uint32_t index = 0u; index < NDS_GUEST_PAGES; ++index)
        if (mem[index].read || mem[index].write || NDS_WRITE_PAGES(mem)[index]) return true;
    return false;
}
}  // namespace

#if defined(NDS_OFFLINE_ARM7)
// During bootstrap the service may be selected but not active yet.
bool nds_offline_arm7_active() { return false; }
bool nds_offline_arm7_selected() { return offline_selected; }
bool nds_offline_arm7_try_takeover(uint64_t, std::string*) { return false; }
void nds_offline_arm7_advance(uint64_t) {}
uint64_t nds_offline_arm7_next_event(uint64_t) { return UINT64_MAX; }
uint64_t nds_next_timer_overflow_time_for_cpu(int) { return UINT64_MAX; }
bool nds_offline_arm7_import(const std::vector<uint8_t>&, std::string*) { return false; }
bool nds_offline_arm7_snapshot(std::vector<uint8_t>*, std::string*) { return false; }
bool nds_offline_arm7_validate(const std::vector<uint8_t>&, std::string*) { return false; }
void nds_offline_sound_before_write(const uint8_t*, uint32_t, uint64_t) {}
#endif

int main() {
    // CP15 reset refreshes the map before there is any RAM.
    context = "before RAM";
    cp15_reset();
    for (NdsCpu cpu : kCpus) {
        check(nds_page_tables_stale(cpu), "stale until the first rebuild");
        nds_page_tables_refresh(cpu);
        check(!nds_page_tables_stale(cpu) && !any_entry(cpu), "empty");
    }
    const FnPage* const first[2] = {nds_page_table(NDS_ARM9), nds_page_table(NDS_ARM7)};
    bus_init();
    check(nds_page_tables_stale(NDS_ARM9) && nds_page_tables_stale(NDS_ARM7), "stale with RAM");
    cp15_reset();
    runtime_init(nullptr);
    fill();

    for (const Tcm& tcm : kTcm) {
        place(tcm);
        for (g_test_wramcnt = 0u; g_test_wramcnt < 4u; ++g_test_wramcnt) {
            context = std::string(tcm.name) + ", WRAMCNT " + std::to_string(g_test_wramcnt);
            // Each CPU's tables, with that CPU and with the other one active.
            for (NdsCpu active : kCpus) {
                bus_fast_refresh();
                for (NdsCpu cpu : kCpus) {
                    check(nds_page_tables_stale(cpu), "a remap makes both stale");
                    g_nds_active = active;
                    nds_page_tables_refresh(cpu);
                    check(!nds_page_tables_stale(cpu) && active_is(active), "rebuilt in place");
                    g_nds_active = cpu;
                    // WRAMCNT moves nothing above 0x04000000.
                    sweep(cpu, active == cpu, g_test_wramcnt ? 0x4000u : 1u << 20);
                }
            }
        }
    }

    context = "protected page";
    g_test_wramcnt = 0u;
    place(kTcm[1]);
    for (NdsCpu cpu : kCpus) nds_page_tables_refresh(cpu);
    const uint32_t* cell = bus_page_cell(7, 0x02005000u);
    check(cell && cell == bus_page_cell(9, 0x02005000u + kNdsMainRamBytes % 0x01000000u),
          "one cell for all aliases");
    const auto written_by = [](NdsCpu cpu) {
        const FnPage* const mem = nds_page_table(cpu);
        int entries = 0;
        for (uint32_t alias = 0x02005000u; alias < 0x03000000u; alias += kNdsMainRamBytes) {
            check(mem[alias >> 12].read != 0u, "reads stay inline");
            entries += mem[alias >> 12].write != 0u;
        }
        return entries;
    };
    const int aliases = int(0x01000000u / kNdsMainRamBytes);
    check(written_by(NDS_ARM9) == aliases && written_by(NDS_ARM7) == aliases, "entries at first");
    nds_protect_page(cell);   // as the ARM7 JIT does, with the ARM9's tables in use
    check(written_by(NDS_ARM9) == 0 && written_by(NDS_ARM7) == 0, "gone at once for both CPUs");
    place(kTcm[2]);
    for (NdsCpu cpu : kCpus) refresh_and_sweep(cpu);
    check(written_by(NDS_ARM9) == 0 && written_by(NDS_ARM7) == 0, "and after a remap");
    check(nds_page_table(NDS_ARM9)[0x02006000u >> 12].write != 0u,
          "the next page keeps its entry");

    context = "new backing";
    bus_init();
    check(!any_entry(NDS_ARM9) && !any_entry(NDS_ARM7), "no entry into the old one");
    check(!nds_page_protected(bus_page_cell(7, 0x02005000u)), "nothing protected");
    for (NdsCpu cpu : kCpus) {
        refresh_and_sweep(cpu);
        check(first[cpu] == nds_page_table(cpu), "tables never move");
    }

#if defined(NDS_OFFLINE_ARM7)
    context = "offline sound selected before takeover";
    offline_selected = true;
    bus_init();
    for (NdsCpu cpu : kCpus) refresh_and_sweep(cpu);
#endif

    if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    std::puts("guest_pages_test: all checks passed");
    return 0;
}
