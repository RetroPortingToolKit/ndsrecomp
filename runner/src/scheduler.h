// scheduler.h — dual-CPU interleave for the DS runner.
//
// The DS has two cores on one timeline: ARM9 (~67 MHz) + ARM7 (~33 MHz),
// sharing main RAM. The generated code operates on the single active
// `g_cpu`, so the scheduler context-switches it (and g_nds_active) between
// CPUs at slice boundaries. The call-return stack is empty at every slice
// boundary (the cooperative yield unwinds the host stack, each frame
// cancelling its pushed return), so only the ArmCpuState is swapped.

#pragma once

#include <cstdint>

void scheduler_init();
void scheduler_reset_cpu(int cpu, uint32_t pc, uint32_t cpsr);
// Direct-boot entry state for one core (melonDS NDS::SetupDirectBoot):
// resets the core to `entry` in SVC mode (IRQ+FIQ masked, Thumb from
// entry bit 0), then sets R12 = R14 = entry, the active SP, and the
// banked IRQ/SVC stack pointers. The active R13 IS the SVC bank while
// the mode is SVC — both are still set separately, exactly as melonDS
// does, so a later mode round-trip observes the same values the oracle's
// would.
// Exact entry registers: all zero but SP, LR and PC, in the mode CPSR names.
void scheduler_set_cpu_registers(int cpu, uint32_t entry, uint32_t sp, uint32_t cpsr);
void scheduler_set_cpu_boot(int cpu, uint32_t entry, uint32_t sp,
                            uint32_t sp_irq, uint32_t sp_svc);

struct SchedResult {
    bool        halted[2];
    const char* reason[2];
    uint64_t    cycles[2];
    uint64_t    rounds;
};

struct NdsSchedulerProfile {
    uint64_t next_event_ns;
    uint64_t arm9_ns;
    uint64_t arm7_ns;
    uint64_t devices_ns;
    uint64_t sampled_round_ns;
    uint64_t sampled_rounds;
    // Sub-buckets. switch_ns is sampled (same 1-in-1009 rounds); switches and
    // crs_words are exact whole-run counters (an increment is too cheap to
    // gate). The devices split shares the sampled rounds.
    uint64_t switch_ns;
    uint64_t switches;
    uint64_t crs_words;
    uint64_t display_ns;
    uint64_t spu_ns;
    uint64_t wifi_ns;
    uint64_t rtc_ns;
    uint64_t sysev_ns;
    // Total rounds observed while profiling (exact, not sampled) — the
    // denominator for switches/round in the report.
    uint64_t rounds;
    uint64_t arm7_wakes;
    uint64_t offline_rounds;
    // Always on: where the ARM9 stood at the end of its slice, against the target
    // of the round. A round lasts until where it stood, so with the targets this
    // accounts for all of the time, and for what a CPU provider changes in the
    // number of rounds.
    uint64_t arm9_slices_late, arm9_cycles_late;
    uint64_t arm9_slices_early, arm9_cycles_early;
    // Always on: what ended the rounds. One count for each round, by whether the
    // ARM9 ran in it. `limit` is the 64 cycles between two looks at the other CPU,
    // `deadline` a device event known at the start of the round, `shortened` one
    // that an access in the slice brought forward, `stopped` a HALT or a DMA of the
    // ARM9. An idle wait is one round, up to its event or timer.
    struct RoundEnds {
        uint64_t limit, deadline, timer, shortened, stopped;
    } rounds_run, rounds_waited;
};

// Opt-in coarse sampler used by the release profiler. It samples one complete
// scheduler round out of every 1009 so profiling does not materially change
// the 64-cycle interleave it is measuring. Zeroes are returned unless
// NDS_PROFILE_SCHED is present in the environment.
void scheduler_profile_reset();
void scheduler_profile(NdsSchedulerProfile* out);

struct NdsSchedulerDebugState {
    uint8_t started[2];
    uint8_t terminal_halted[2];
    uint8_t guest_halted[2];
    uint8_t halt_wake_pending[2];
    uint8_t dma_stalled[2];
    uint64_t cycles[2];
    uint64_t system_timestamp;
    uint64_t next_event_timestamp;
    uint64_t next_timer_overflow;
    const char* halt_reason[2];
};
void scheduler_debug_state(NdsSchedulerDebugState* out);

// Interleave both CPUs until ARM9 reaches `arm9_cycle_budget` or both CPUs
// have terminally halted. ARM9 runs ~2× the cycles per round (clock ratio).
SchedResult scheduler_run(uint64_t arm9_cycle_budget);

// Run rounds until `after_round(state)` returns true. It is called once after
// every finished round, on the scheduler's thread and with no round open, so it
// can count rounds and compare one with the last. A provider that keeps guest
// functions on the host stack across rounds calls it from there; everything
// that runs more than one round goes through here so that it can.
//
// The ARM9's terminal halt also ends the run, after that round's callback: its
// clock carries the system timestamp, which stands still from then on, so a
// limit in time would never be reached. A caller that wants more rounds anyway
// calls again; each call runs at least one.
enum class SchedulerStop { until, arm9_halted };
SchedulerStop scheduler_run_until(bool (*after_round)(void* state), void* state);
template <class AfterRound>
SchedulerStop scheduler_run_until(AfterRound& after_round) {
    return scheduler_run_until(
        [](void* state) -> bool { return (*static_cast<AfterRound*>(state))(); },
        &after_round);
}
// Exactly one round.
void scheduler_run_round();

// ── Guest functions on the host stack (function_provider.h) ─────────────
// `run` runs the ARM9 in the open slice when its executor is function-native. It
// may stay for many rounds: at the end of a slice it calls scheduler_service_arm9
// and returns only when that, or something else, tells it to leave.
void scheduler_use_function_provider(void (*run)());
// Runs of that kind now on the scheduler's host stack.
extern uint32_t g_nds_function_depth;
// Finish the ARM9's slice and its round and begin the next ones, up to the next
// slice in which the ARM9 has something to run. The ARM9's state must be complete
// in g_cpu. `none`: that slice is open, and g_cpu is the ARM9 again, with all
// registers but R15 and CPSR as they were. Otherwise the reason to leave; the
// round is closed then and g_cpu may be the ARM7.
enum class FnLeave : uint8_t;
FnLeave scheduler_service_arm9();
struct SchedulerFunctionCounters {
    uint64_t failed_asserts;    // of scheduler_service_arm9; each halts the CPU
    uint64_t cleared_unwind;    // unwind flags that the ARM7's slice left set
};
extern SchedulerFunctionCounters g_nds_function_service;
const char* scheduler_offline_takeover_status();

// Terminally halt both CPU slots for a fatal device/frontend failure raised
// outside CPU dispatch. Unlike nds_halt(), this survives the next slice setup.
void scheduler_terminal_halt_all(const char* reason);

// Inspect a CPU's saved state after a run (for reporting).
const struct ArmCpuState& scheduler_cpu_state(int cpu);
uint64_t scheduler_cpu_cycles(int cpu);
uint64_t scheduler_system_timestamp();
uint64_t scheduler_next_event_timestamp();
bool scheduler_cpu_terminal_halted(int cpu);
const char* scheduler_cpu_halt_reason(int cpu);

// Save/load may run only synchronously on the scheduler's owning thread,
// between rounds and with no guest function on the host stack (one that is
// suspended there would go on with the state from before a load). A
// control/debug thread is rejected rather than racing live state; the
// owner-thread contract avoids a lock in every scheduler round.
bool scheduler_savestate_quiescent();
bool scheduler_savestate_begin();
void scheduler_savestate_end();

// Experimental peer-asleep event windows, fenced by every MMIO access.
void scheduler_performance_io_fence();
// True while a slice may run to the next event instead of the lockstep grid.
bool scheduler_performance_window();
void scheduler_performance_window_counts(uint64_t* windows,uint64_t* fences);
