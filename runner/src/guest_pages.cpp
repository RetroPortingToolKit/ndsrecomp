#include "guest_pages.h"

#include "native_ram.h"
#include "state.h"
#if defined(NDS_ARM9_DYNARMIC)
#include "arm9_native.h"
#endif
#if defined(NDS_OFFLINE_ARM7)
#include "offline_arm7.h"
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>
#include <vector>

namespace {
constexpr uint32_t kObservedPage = 0x027E0000u;

struct Tables {
    FnPage* const pages;
    const NdsWritePage** const stores;       // NDS_WRITE_PAGES(pages)
    std::vector<uint32_t> filled;            // indices with a read entry
    uint32_t writable = 0;
    uint64_t mapping = ~uint64_t{0};         // g_busf_mapping_generation

    Tables() : Tables(allocate()) {}
    void clear() {
        for (const uint32_t index : filled) {
            pages[index] = {};
            stores[index] = nullptr;
        }
        filled.clear();
        writable = 0;
        mapping = ~uint64_t{0};
    }

private:
    explicit Tables(void* memory)
        : pages(static_cast<FnPage*>(memory)),
          stores(static_cast<const NdsWritePage**>(static_cast<void*>(pages + NDS_GUEST_PAGES))) {}
    // Zeroed on demand by the host, so only the parts in use cost memory.
    static void* allocate() {
        void* memory = std::calloc(NDS_GUEST_PAGES, sizeof(FnPage) + sizeof(NdsWritePage*));
        if (!memory) throw std::bad_alloc();
        return memory;
    }
};
Tables* g_tables[2];
Tables& tables(NdsCpu cpu) {
    if (!g_tables[cpu]) g_tables[cpu] = new Tables;
    return *g_tables[cpu];
}
std::vector<NdsWritePage> g_write_pages;     // by bus_physical_page

struct PageState {
    const uint32_t* cell = nullptr;
    uint32_t seen = 0u;          // generation at the last mark or notice
    uint8_t  marks = 0u;         // NdsCodePage
    bool     is_protected = false;
    bool     noted = false;      // in g_notices.written
};
std::vector<PageState> g_pages;  // by bus_physical_page
NdsCodeNotices g_notices;
bool g_urgent = false;

PageState* state_of(const uint32_t* cell) {
    const int page = bus_physical_page(cell);
    if (page < 0) return nullptr;
    if (g_pages.empty()) g_pages.resize(bus_physical_page_count());
    return &g_pages[static_cast<uint32_t>(page)];
}

void urgent() {
    g_urgent = true;
    runtime_clear_fast_limit();
}

void note(PageState& page) {
    page.seen = *page.cell;
    if (!page.noted) {
        page.noted = true;
        g_notices.written.push_back({page.cell, 0u});
    }
    if (page.marks & kNdsCodeBound) urgent();
}
}  // namespace

uint32_t g_nds_code_pages = 0u;

void nds_protect_page(const uint32_t* cell) {
    PageState* state = state_of(cell);
    if (!state || state->is_protected) return;
    state->is_protected = true;
    if (!g_write_pages.empty()) {
        const NdsWritePage* page = &g_write_pages[static_cast<uint32_t>(bus_physical_page(cell))];
        for (Tables* t : g_tables) {
            if (!t) continue;
            for (const uint32_t index : t->filled)
                if (t->stores[index] == page) {
                    t->stores[index] = nullptr;
                    t->pages[index].write = 0u;
                    --t->writable;
                }
        }
    }
#if defined(NDS_ARM9_DYNARMIC)
    nds_arm9_native_protect_page(cell);
#endif
}

bool nds_page_protected(const uint32_t* cell) {
    const PageState* state = state_of(cell);
    return state && state->is_protected;
}

const FnPage* nds_page_table(NdsCpu cpu) { return tables(cpu).pages; }

uint32_t nds_inline_store_pages(NdsCpu cpu) {
    return g_tables[cpu] ? g_tables[cpu]->writable : 0u;
}

bool nds_page_tables_stale(NdsCpu cpu) {
    return !g_tables[cpu] || g_tables[cpu]->mapping != g_busf_mapping_generation;
}

void nds_page_tables_refresh(NdsCpu cpu) {
    Tables& t = tables(cpu);
    t.clear();
#if defined(NDS_OFFLINE_ARM7)
    // Only the offline sound service needs runtime_before_ram_write. Selection
    // is fixed before boot. Takeover and reset can change its active state
    // without changing the memory map, so keep callbacks throughout selection.
    const bool inline_stores = !nds_offline_arm7_selected();
#else
    constexpr bool inline_stores = true;
#endif
    if (g_write_pages.empty()) g_write_pages.resize(bus_physical_page_count());
    struct View {                            // NdsNativeRam maps for the active CPU
        const NdsCpu old = g_nds_active;
        explicit View(NdsCpu cpu) { g_nds_active = cpu; }
        ~View() { g_nds_active = old; }
    } view(cpu);
    const auto add = [&](uint64_t first, uint64_t limit) {
        for (uint64_t at = first & ~uint64_t{4095}; at < limit && at < 0x100000000ull; at += 4096u) {
            const uint32_t address = static_cast<uint32_t>(at);
            const NdsNativeRam ram = NdsNativeRam::page(address);
            if (!ram) continue;
            const uint32_t index = address >> 12;
            t.filled.push_back(index);
            const uintptr_t host = reinterpret_cast<uintptr_t>(ram.window->data + ram.offset) - address;
            t.pages[index].read = host;
            uint32_t* cell = ram.window->gen + (ram.offset >> 12);
            if (!inline_stores || address == kObservedPage || nds_page_protected(cell)) continue;
            NdsWritePage& page = g_write_pages[static_cast<uint32_t>(bus_physical_page(cell))];
            page = {ram.window->data + ram.offset, ram.window->written + ram.offset, cell};
            // An overlapping TCM window can visit the same address twice.
            if (!t.stores[index]) ++t.writable;
            t.stores[index] = &page;
            t.pages[index].write = host;
        }
    };
    add(0x02000000u, 0x04000000u);
    if (cpu == NDS_ARM9) {
        add(0u, g_busf_itcm_limit);
        add(g_busf_dtcm_base, uint64_t{g_busf_dtcm_base} + g_busf_dtcm_limit);
    }
    t.mapping = g_busf_mapping_generation;
}

void nds_mark_code_page(const uint32_t* cell, uint8_t marks) {
    PageState* state = state_of(cell);
    if (!state) return;
    if (marks) nds_protect_page(cell);
    if (marks && !state->marks) {
        ++g_nds_code_pages;
        state->cell = cell;
        state->seen = *cell;
    } else if (!marks && state->marks) {
        --g_nds_code_pages;
    }
    state->marks = marks;
}

void nds_code_pages_written(const uint32_t* first, uint32_t count) {
    if (!first || !count) {
        for (PageState& page : g_pages)
            if (page.marks && page.seen != *page.cell) note(page);
        return;
    }
    const int index = bus_physical_page(first);
    if (index < 0 || g_pages.empty()) return;
    const size_t begin = static_cast<size_t>(index);
    const size_t end = std::min<size_t>(begin + count, g_pages.size());
    for (size_t i = begin; i < end; ++i)
        if (g_pages[i].marks) note(g_pages[i]);
}

void nds_code_remapped() {
    // Only a provider that uses the tables can have code or data entries that
    // the new mapping makes wrong; the others keep their deadline.
    if (!g_tables[NDS_ARM9] && !g_tables[NDS_ARM7]) return;
    g_notices.remapped = true;
    urgent();
}

bool nds_code_notices_pending() { return g_urgent || !g_notices.written.empty(); }
bool nds_code_notices_urgent() { return g_urgent; }

NdsCodeNotices nds_take_code_notices() {
    NdsCodeNotices taken = std::move(g_notices);
    g_notices = {};
    g_urgent = false;
    for (NdsCodeNotices::Page& page : taken.written) {
        PageState* state = state_of(page.cell);
        state->noted = false;
        page.marks = state->marks;
    }
    return taken;
}

void nds_guest_pages_reset() {
    for (Tables* t : g_tables)
        if (t) t->clear();
    g_write_pages.clear();
    g_notices.written.clear();
    if (g_nds_code_pages) {
        g_notices.replaced = true;
        urgent();
    }
    g_nds_code_pages = 0u;
    g_pages.clear();
}
