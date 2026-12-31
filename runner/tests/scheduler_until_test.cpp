// scheduler_until_test.cpp -- scheduler_run_until and its callers, on the real
// scheduler, runtime and bus. Guest code is a pair of static functions; devices
// are the stubs of savestate_test_stubs.cpp.
#include "io.h"
#include "runtime_arm.h"
#include "scheduler.h"
#include "state.h"

#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
}

constexpr uint32_t kLoop9 = 0x02004000u, kLoop7 = 0x02008000u;
uint64_t steps[2];
uint64_t halt_at[2], throw_at;   // step of that CPU; 0 = never
bool quiescent_in_guest;

// One "instruction" of an endless guest loop.
template <int Cpu, uint32_t Pc> void loop() {
    ++steps[Cpu];
    quiescent_in_guest |= scheduler_savestate_quiescent();
    if (halt_at[Cpu] && steps[Cpu] == halt_at[Cpu]) nds_halt("test halt");
    if (Cpu == 0 && throw_at && steps[0] == throw_at) throw std::runtime_error("device");
    runtime_tick(Cpu == 0 ? 7u : 3u);
    ++g_cpu.R[4];
    g_cpu.R[15] = Pc;
}
const NdsDispatchEntry entry9[] = {{kLoop9, 0, loop<0, kLoop9>, nullptr}};
const NdsDispatchEntry entry7[] = {{kLoop7, 0, loop<1, kLoop7>, nullptr}};

void reset() {
    steps[0] = steps[1] = halt_at[0] = halt_at[1] = throw_at = 0;
    quiescent_in_guest = false;
    g_cpu = {};
    runtime_deferred_cycles_set(0);
    runtime_call_stack_restore(nullptr, 0);
    scheduler_init();
    scheduler_reset_cpu(0, kLoop9, 0xDFu);
    scheduler_reset_cpu(1, kLoop7, 0xDFu);
}

struct Clock {
    uint64_t system, cycles9, cycles7, steps9, steps7;
    bool operator==(const Clock&) const = default;
};
Clock now() {
    return {scheduler_system_timestamp(), scheduler_cpu_cycles(0),
            scheduler_cpu_cycles(1), steps[0], steps[1]};
}

// What scheduler_run(budget) did when it was itself the loop over rounds.
SchedResult reference_run(uint64_t budget) {
    uint64_t rounds = 0, last9 = 0, stall = 0;
    while (scheduler_cpu_cycles(0) < budget &&
           !(scheduler_cpu_terminal_halted(0) && scheduler_cpu_terminal_halted(1))) {
        scheduler_run_round();
        ++rounds;
        if (scheduler_cpu_cycles(0) == last9) {
            if (++stall == 2000000u) break;
        } else {
            stall = 0;
            last9 = scheduler_cpu_cycles(0);
        }
    }
    SchedResult r{};
    for (int c = 0; c < 2; ++c) {
        r.halted[c] = scheduler_cpu_terminal_halted(c);
        r.cycles[c] = scheduler_cpu_cycles(c);
    }
    r.rounds = rounds;
    return r;
}
void compare_run(uint64_t budget, uint64_t halt9, uint64_t halt7, const char* what) {
    reset();
    halt_at[0] = halt9; halt_at[1] = halt7;
    const SchedResult a = reference_run(budget);
    const Clock at_a = now();
    reset();
    halt_at[0] = halt9; halt_at[1] = halt7;
    const SchedResult b = scheduler_run(budget);
    check(a.rounds > 1 && a.rounds == b.rounds && a.halted[0] == b.halted[0] &&
          a.halted[1] == b.halted[1] && a.cycles[0] == b.cycles[0] &&
          a.cycles[1] == b.cycles[1] && at_a == now(), what);
}

void rounds() {
    constexpr int kRounds = 500;
    reset();
    for (int i = 0; i < kRounds; ++i) scheduler_run_round();
    const Clock single = now();
    check(single.steps9 > kRounds && single.steps7 > kRounds, "both CPUs ran");

    // The same rounds in one call. The callback sees every one of them, after
    // it is finished: time has moved on and no round is open.
    reset();
    int calls = 0;
    bool advanced = true, closed = true;
    uint64_t last = scheduler_system_timestamp();
    auto after = [&] {
        advanced &= scheduler_system_timestamp() > last;
        last = scheduler_system_timestamp();
        closed &= scheduler_savestate_quiescent();
        return ++calls == kRounds;
    };
    check(scheduler_run_until(after) == SchedulerStop::until, "stopped by the callback");
    check(calls == kRounds, "one call per round");
    check(advanced, "called after the round, not before it");
    check(closed, "called with no round open");
    check(!quiescent_in_guest, "a round is open while guest code runs");
    check(now() == single, "same rounds as scheduler_run_round");
}

void terminal_halts() {
    // ARM9 alone. Its clock carries the timestamp, so a limit in time would
    // never be reached: the call has to come back by itself.
    reset();
    halt_at[0] = 1000;
    int calls = 0;
    auto never = [&] { ++calls; return false; };
    check(scheduler_run_until(never) == SchedulerStop::arm9_halted, "returns when ARM9 halts");
    check(scheduler_cpu_terminal_halted(0) && !scheduler_cpu_terminal_halted(1), "ARM9 alone halted");
    check(std::string(scheduler_cpu_halt_reason(0)) == "test halt", "with its reason");
    check(steps[0] == 1000, "in the round of the halt");
    check(scheduler_cpu_cycles(1) >= scheduler_system_timestamp(), "that round was finished");
    const uint64_t stopped = scheduler_system_timestamp();
    calls = 0;
    check(scheduler_run_until(never) == SchedulerStop::arm9_halted && calls == 1,
          "later calls still run one round each");
    check(scheduler_system_timestamp() == stopped, "and time stands still");

    // The callback has the first word when both apply.
    auto at_once = [] { return true; };
    check(scheduler_run_until(at_once) == SchedulerStop::until, "limit before halt");

    // ARM7 alone changes nothing for the ARM9.
    reset();
    halt_at[1] = 1000;
    calls = 0;
    auto more = [&] { return ++calls == 2000; };
    check(scheduler_run_until(more) == SchedulerStop::until && calls == 2000, "ARM7 halt goes on");
    check(scheduler_cpu_terminal_halted(1) && !scheduler_cpu_terminal_halted(0), "ARM7 alone halted");
}

void savestate_gate() {
    reset();
    check(scheduler_savestate_begin(), "between rounds");
    g_nds_function_depth = 1;
    check(!scheduler_savestate_quiescent() && !scheduler_savestate_begin(),
          "not with guest functions on the host stack");
    g_nds_function_depth = 0;
    check(scheduler_savestate_quiescent(), "again once they are gone");
}

void exceptions() {
    reset();
    throw_at = 1000;
    int calls = 0;
    auto after = [&] { ++calls; return false; };
    bool caught = false;
    try { scheduler_run_until(after); } catch (const std::runtime_error&) { caught = true; }
    const int before = calls;
    check(caught && before > 0, "an exception passes through");
    check(scheduler_savestate_quiescent(), "and closes the round");
    throw_at = 0;
    auto once = [&] { ++calls; return true; };
    check(scheduler_run_until(once) == SchedulerStop::until && calls == before + 1, "the next round opens normally");
}
}  // namespace

int main() {
    bus_init();
    cp15_reset();
    runtime_init(nullptr);
    nds_register_dispatch(NDS_ARM9, entry9, 1, 0xFFFF0000u);
    nds_register_dispatch(NDS_ARM7, entry7, 1, 0u);
    rounds();
    terminal_halts();
    savestate_gate();
    exceptions();
    compare_run(200000, 0, 0, "scheduler_run to its budget");
    compare_run(200000, 900, 900, "scheduler_run with both CPUs halted");
    compare_run(200000, 0, 900, "scheduler_run with ARM7 halted");
    compare_run(200000, 900, 0, "scheduler_run with ARM9 halted: the stall limit, as before");
    if (failures) return 1;
    std::puts("scheduler_until_test: all checks passed");
    return 0;
}
