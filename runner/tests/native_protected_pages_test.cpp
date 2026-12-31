// native_protected_pages_test.cpp -- the real JIT feeds the engine's protected
// pages (guest_pages.h) in every build: a page translated for one CPU has no
// inline write entry for the other one, on any alias and after a remap.
#include "arm9_native.h"
#include "execution_model.h"
#include "guest_pages.h"
#include "native_store_pages.h"
#include "runtime_arm.h"
#include "scheduler.h"
#include "state.h"

#include <cstdint>
#include <cstdio>
#include <string>

extern uint8_t g_test_wramcnt;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
}

struct Page { uint8_t* data; uint8_t* written; uint32_t* generation; };

constexpr uint32_t kLoop9 = 0x02004000u, kLoop7 = 0x02006000u, kWram = 0x03000000u;
constexpr uint32_t kMirror = 0x00400000u;

void put_loop(int cpu, uint32_t at) {
    bus_device_write32(cpu, at, 0xE2844001u);       // add r4, r4, #1
    bus_device_write32(cpu, at + 4u, 0xEAFFFFFDu);  // b at
}

void remap(uint8_t wramcnt) {
    g_test_wramcnt = wramcnt;
    bus_fast_refresh();
}

void run(int rounds) {
    auto after = [&] { return --rounds == 0; };
    scheduler_run_until(after);
}

void start(uint32_t loop7) {
    scheduler_init();
    scheduler_reset_cpu(0, kLoop9, 0xDFu);
    scheduler_reset_cpu(1, loop7, 0xDFu);
}

// Entries of the published-store table that `cpu` would use now.
struct Table {
    NdsNativeStorePages<Page> pages;
    explicit Table(NdsCpu cpu) {
        const NdsCpu old = g_nds_active;
        g_nds_active = cpu;
        pages.refresh(NdsProtectedPages{});
        g_nds_active = old;
    }
    bool has(uint32_t address) const { return pages.at(address) != nullptr; }
};
}  // namespace

int main() {
    bus_init();
    cp15_reset();
    runtime_init(nullptr);
    g_runtime_deep_trace = 0u;   // the JIT declines while rings record
    std::string error;
    check(nds_execution_model_select("default", "", error) && nds_performance_execution(),
          "the JIT is selected");
    put_loop(9, kLoop9);
    put_loop(7, kLoop7);

    check(!nds_page_protected(bus_page_cell(7, kLoop7)), "nothing is protected at first");
    check(Table(NDS_ARM9).has(kLoop7), "and the page has a write entry");
    start(kLoop7);
    run(50);
    NdsNativeCounters jit[2];
    nds_arm9_native_counters(jit);
    check(jit[0].entries && jit[0].compiled && jit[1].entries && jit[1].compiled,
          "both CPUs ran translated code");
    check(scheduler_cpu_state(0).R[4] > 100u && scheduler_cpu_state(1).R[4] > 100u,
          "and got somewhere");
    check(nds_page_protected(bus_page_cell(7, kLoop7)), "ARM7 code is protected");
    check(nds_page_protected(bus_page_cell(9, kLoop9)), "ARM9 code is protected");
    check(!nds_page_protected(bus_page_cell(9, kLoop7 + 0x1000u)), "the next page is not");
    for (NdsCpu cpu : {NDS_ARM9, NDS_ARM7}) {
        const Table table(cpu);
        for (uint32_t alias = 0u; alias < 0x01000000u; alias += kMirror)
            check(!table.has(kLoop7 + alias) && !table.has(kLoop9 + alias),
                  "no write entry on any alias");
        check(table.has(kLoop7 + 0x1000u), "other pages keep theirs");
    }

    // Shared WRAM that only the ARM7 sees while it translates code there. The
    // ARM9 gets a view of the same page later.
    remap(3u);
    put_loop(7, kWram);
    start(kWram);
    run(50);
    check(scheduler_cpu_state(1).R[4] > 100u, "ARM7 ran from shared WRAM");
    check(!Table(NDS_ARM9).has(kWram), "the ARM9 has no view of it yet");
    remap(0u);
    check(bus_page_cell(9, kWram) && nds_page_protected(bus_page_cell(9, kWram)),
          "after the remap it is the same protected page");
    {
        const Table table(NDS_ARM9);
        check(!table.has(kWram) && !table.has(kWram + 0x8000u), "without a write entry");
        check(table.has(kWram + 0x1000u), "its neighbour has one");
        check(!table.has(kLoop7) && !table.has(kLoop7 + kMirror), "main RAM is as before");
    }

    // A translated store to a page with bound code sends the notice.
    const uint32_t* bound = bus_page_cell(9, 0x02009000u);
    nds_mark_code_page(bound, kNdsCodeBound);
    for (int cpu : {0, 1}) {
        const uint32_t at = cpu ? 0x0200C000u : 0x0200B000u;
        bus_device_write32(cpu ? 7 : 9, at, 0xE58D4000u);        // str r4, [sp]
        bus_device_write32(cpu ? 7 : 9, at + 4u, 0xEAFFFFFDu);   // b at
        start(kLoop7);
        scheduler_set_cpu_registers(cpu, at, 0x02409010u, 0xDFu);   // through a mirror
        nds_take_code_notices();
        run(3);
        const NdsCodeNotices taken = nds_take_code_notices();
        check(taken.written.size() == 1u && taken.written[0].cell == bound,
              cpu ? "noted for the ARM7" : "noted for the ARM9");
    }

    // Only a new backing store empties the set, not the reset of one provider.
    nds_arm7_native_release();
    nds_arm9_native_clear();
    check(nds_page_protected(bus_page_cell(7, kLoop7)), "a JIT reset keeps the set");
    bus_init();
    check(!nds_page_protected(bus_page_cell(7, kLoop7)) && Table(NDS_ARM9).has(kLoop7),
          "bus_init empties it");

    if (failures) return 1;
    std::puts("native_protected_pages_test: all checks passed");
    return 0;
}
