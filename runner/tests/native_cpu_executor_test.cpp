// native_cpu_executor_test.cpp -- the executor is a choice per CPU: with the
// real JIT and the real scheduler, one CPU keeps the JIT while the other one
// runs its static bank, under an unchanged profile.
#include "arm9_native.h"
#include "execution_model.h"
#include "runtime_arm.h"
#include "scheduler.h"
#include "state.h"

#include <cstdint>
#include <cstdio>
#include <string>

namespace {
int failures = 0;
void check(bool ok, const std::string& what) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
}

constexpr uint32_t kLoop[2] = {0x02004000u, 0x02006000u};
uint64_t static_steps[2];

// The static form of the loop below, one pass.
template <int Cpu> void bank() {
    ++static_steps[Cpu];
    ++g_cpu.R[4];
    runtime_tick(4u);
    g_cpu.R[15] = kLoop[Cpu];
}
const NdsDispatchEntry bank9[] = {{kLoop[0], 0, bank<0>, nullptr}};
const NdsDispatchEntry bank7[] = {{kLoop[1], 0, bank<1>, nullptr}};

struct Run {
    bool jit[2], fixed[2];   // which executor ran on each CPU
};
Run run() {
    scheduler_init();
    scheduler_reset_cpu(0, kLoop[0], 0xDFu);
    scheduler_reset_cpu(1, kLoop[1], 0xDFu);
    NdsNativeCounters before[2], after[2];
    nds_arm9_native_counters(before);
    static_steps[0] = static_steps[1] = 0u;
    int rounds = 50;
    auto done = [&] { return --rounds == 0; };
    scheduler_run_until(done);
    nds_arm9_native_counters(after);
    Run out{};
    for (int cpu : {0, 1}) {
        check(scheduler_cpu_state(cpu).R[4] > 100u, "both CPUs get somewhere");
        out.jit[cpu] = after[cpu].entries != before[cpu].entries;
        out.fixed[cpu] = static_steps[cpu] != 0u;
    }
    return out;
}
}  // namespace

int main() {
    bus_init();
    cp15_reset();
    runtime_init(nullptr);
    g_runtime_deep_trace = 0u;   // the JIT declines while rings record
    for (int cpu : {0, 1}) {
        bus_device_write32(cpu ? 7 : 9, kLoop[cpu], 0xE2844001u);       // add r4, r4, #1
        bus_device_write32(cpu ? 7 : 9, kLoop[cpu] + 4u, 0xEAFFFFFDu);  // b loop
    }
    nds_register_dispatch(NDS_ARM9, bank9, 1u, 0xFFFF0000u);
    nds_register_dispatch(NDS_ARM7, bank7, 1u, 0u);

    std::string error;
    check(nds_execution_model_select("default", "", error) && nds_performance_execution(), "JIT profile");
    const std::string usual = nds_execution_model_identity();
    using E = NdsExecutor;
    const struct { const char* name; E arm9, arm7; } cases[] = {
        {"both on the JIT", E::jit, E::jit},
        {"ARM9 static, ARM7 on the JIT", E::static_banks, E::jit},
        {"ARM9 on the JIT, ARM7 static", E::jit, E::static_banks},
        {"both static", E::static_banks, E::static_banks},
        {"back on the JIT", E::jit, E::jit},
    };
    for (const auto& c : cases) {
        const std::string name = c.name;
        const E want[2] = {c.arm9, c.arm7};
        for (int cpu : {0, 1}) check(nds_cpu_executor_select(cpu, want[cpu], error), name + ": selected");
        const Run ran = run();
        for (int cpu : {0, 1}) {
            const std::string who = name + (cpu ? ": ARM7" : ": ARM9");
            check(ran.jit[cpu] == (want[cpu] == E::jit), who + " translated code");
            check(ran.fixed[cpu] == (want[cpu] == E::static_banks), who + " static bank");
        }
        check(nds_performance_execution(), name + ": the profile stays");
        check((usual == nds_execution_model_identity()) == (c.arm9 == E::jit && c.arm7 == E::jit),
              name + ": identity");
    }
    if (failures) return 1;
    std::puts("native_cpu_executor_test: all checks passed");
    return 0;
}
