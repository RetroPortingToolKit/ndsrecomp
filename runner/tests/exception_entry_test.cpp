// exception_entry_test.cpp -- runtime_swi_enter and runtime_irq_enter, the
// halves of runtime_swi and runtime_irq that do not run the handler.
#include "dispatch_stats.h"
#include "runtime_arm.h"
#include "state.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
int failures = 0;
void check(bool ok, const char* cpu, const char* what) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s: %s\n", cpu, what);
}

struct Entry {
    ArmCpuState cpu;
    unsigned long long cycles;
    uint32_t debt;
};
Entry now() { return {g_cpu, g_runtime_cycles, runtime_deferred_cycles()}; }
bool same(const Entry& a, const Entry& b) {
    return std::memcmp(&a.cpu, &b.cpu, sizeof(a.cpu)) == 0 &&
           a.cycles == b.cycles && a.debt == b.debt;
}

int handled;
Entry seen;
// The handler: records what it was entered with, then gives the slice back.
void handler() {
    ++handled;
    seen = now();
    g_runtime_cycles = 1000000u;
}
constexpr uint32_t kHigh = 0xFFFF0000u;
const NdsDispatchEntry vectors9[] = {{kHigh + 0x08u, 0, handler, nullptr},
                                     {kHigh + 0x18u, 0, handler, nullptr}};
const NdsDispatchEntry vectors7[] = {{0x08u, 0, handler, nullptr},
                                     {0x18u, 0, handler, nullptr}};

void prepare(NdsCpu cpu, uint32_t cpsr, uint32_t debt) {
    g_nds_active = cpu;
    std::memset(&g_cpu, 0, sizeof(g_cpu));
    for (uint32_t r = 0; r < 15; ++r) g_cpu.R[r] = 0x1000u + r;
    for (uint32_t b = 0; b < 6; ++b) {
        g_cpu.banked_sp[b] = 0x2000u + b;
        g_cpu.banked_lr[b] = 0x3000u + b;
        g_cpu.banked_spsr[b] = 0x4000u + b;
    }
    g_cpu.R[15] = 0x02001234u;
    g_cpu.cpsr = cpsr;
    g_runtime_cycles = 100u;
    nds_clear_unwinding();
    runtime_call_stack_restore(nullptr, 0);
    nds_slice_begin(1000000u);
    runtime_deferred_cycles_set(debt);
    handled = 0;
}

// Entry alone, then the whole exception from the same state: the handler must
// start from exactly what entry left.
template <class Enter, class Take>
void compare(NdsCpu cpu, uint32_t cpsr, uint32_t debt, uint32_t vector,
             uint32_t mode, uint32_t link, uint32_t bank, Enter enter,
             Take take, const char* name) {
    prepare(cpu, cpsr, debt);
    const uint64_t dispatched = g_nds_dispatch_stats[cpu].exception_dispatch;
    const uint32_t returned = enter();
    const Entry entered = now();
    check(handled == 0, name, "entry runs nothing");
    check(g_nds_dispatch_stats[cpu].exception_dispatch == dispatched, name,
          "and counts no dispatch");
    check(returned == vector && g_cpu.R[15] == vector, name, "stops at the vector");
    check((g_cpu.cpsr & 0x1Fu) == mode && (g_cpu.cpsr & CPSR_I_BIT) &&
          !(g_cpu.cpsr & CPSR_T_BIT), name, "mode, I and T");
    check(g_cpu.banked_spsr[bank] == cpsr && g_cpu.R[14] == link, name, "SPSR and LR");
    check(g_cpu.R[13] == 0x2000u + bank, name, "stack of the new mode");
    check(entered.cycles + entered.debt > 100u + debt, name, "refill charged");

    prepare(cpu, cpsr, debt);
    take();
    check(handled == 1, name, "the whole exception runs the handler once");
    check(g_nds_dispatch_stats[cpu].exception_dispatch == dispatched + 1, name,
          "and counts it");
    check(same(seen, entered), name, "from the state that entry leaves");
}
}  // namespace

int main() {
    bus_init();
    cp15_reset();
    runtime_init(nullptr);
    nds_register_dispatch(NDS_ARM9, vectors9, 2, kHigh);
    nds_register_dispatch(NDS_ARM7, vectors7, 2, 0u);
    const uint32_t thumb_system = 0x6000001Fu | CPSR_T_BIT, arm_user = 0x90000010u;
    for (NdsCpu cpu : {NDS_ARM9, NDS_ARM7}) {
        const bool nine = cpu == NDS_ARM9;
        const uint32_t base = nine ? kHigh : 0u;
        for (uint32_t cpsr : {thumb_system, arm_user}) {
            compare(cpu, cpsr, 0u, base + 0x08u, 0x13u, 0x02001234u,
                    ARM_BANK_SUPERVISOR, [] { return runtime_swi_enter(3); },
                    [] { runtime_swi(3); }, nine ? "ARM9 SWI" : "ARM7 SWI");
            // Out of HALT the refill joins the open debt instead of the clock.
            for (uint32_t debt : {0u, 5u}) {
                compare(cpu, cpsr, debt, base + 0x18u, 0x12u, 0x02001238u,
                        ARM_BANK_IRQ, [] { return runtime_irq_enter(0x02001234u); },
                        [] { runtime_irq(0x02001234u); }, nine ? "ARM9 IRQ" : "ARM7 IRQ");
                check(debt == 0u || (seen.cycles == 100u && seen.debt > debt),
                      nine ? "ARM9 IRQ" : "ARM7 IRQ", "debt stays off the clock");
            }
        }
    }
    if (failures) return 1;
    std::puts("exception_entry_test: all checks passed");
    return 0;
}
