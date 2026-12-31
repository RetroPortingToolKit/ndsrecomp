// scheduler.cpp — see scheduler.h.

#include "scheduler.h"
#include "headroom.h"
#include "execution_model.h"
#include "function_attention.h"
#include "arm9_native_options.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <thread>
#include <string>
#include <utility>

#include "state.h"
#include "savestate.h"
#include "runtime_arm.h"
#include "dispatch_stats.h"
#include "dispatch_timing.h"
#include "emu_profile.h"
#include "io.h"
#include "gpu3d.h"
#include "live_overlay.h"
#include "pc_profile.h"
#include "profile_report.h"
#include "spu.h"
#include "wifi.h"
#if defined(NDS_PLATFORM_EXTENSION)
#include "platform_extension.h"
#endif
#if defined(NDS_OFFLINE_ARM7)
#include "offline_arm7.h"
#endif
#if defined(NDS_ARM9_DYNARMIC)
#include "arm9_native.h"
#endif

namespace {

struct CpuSlot {
    uint32_t    deferred_cycles = 0; // uncommitted ARM::Cycles HALT debt
    ArmCpuState state;        // saved register file when not active
    uint32_t    crs[NDS_RUNTIME_CALL_STACK_CAPACITY]; // saved call-return stack
    uint32_t    crs_depth = 0;//   preemption — a spin may be mid-call)
    uint64_t    cycles = 0;   // this CPU's accumulated cycles
    bool        halted = false;
    const char* reason = nullptr;
    bool        started = false;
};

CpuSlot g_slot[2];
int     g_cur = -1;           // currently-loaded CPU (-1 = none)

NdsSchedulerProfile g_profile{};
uint64_t g_profile_rounds = 0;
#if defined(NDS_OFFLINE_ARM7)
std::string offline_takeover_status;
#endif

// NDS_PROFILE_SCHED: unset = off; "1" or any non-numeric value = the
// established 1-in-1009 round sampler; a number >= 2 = sample 1 round in
// that many. "exact" (or NDS_PROFILE_SCHED=every) = time EVERY round --
// ~3-4% overhead, but heavy-tailed phases (a frame's 3D render burst, a
// blocking local-MP wait) stop being sampling-noise lottery tickets.
uint64_t profile_modulus() {
    static const uint64_t modulus = [] {
        const char* v = std::getenv("NDS_PROFILE_SCHED");
        if (!v) return uint64_t{0};
        if (std::strcmp(v, "exact") == 0 || std::strcmp(v, "every") == 0)
            return uint64_t{1};
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(v, &end, 10);
        if (end != v && *end == '\0' && parsed >= 2)
            return static_cast<uint64_t>(parsed);
        return uint64_t{1009};
    }();
    return modulus;
}

bool profiling() { return profile_modulus() != 0; }

using ProfileClock = std::chrono::steady_clock;

void profile_add(uint64_t& dst, ProfileClock::time_point start) {
    dst += static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            ProfileClock::now() - start).count());
}

// melonDS-faithful timeline (docs/scheduler_design.md, Commit A). g_sys_timestamp
// is in SYSTEM cycles (= ARM7 cycles = ARM9 cycles >> kArm9ClockShift).
// g_slot[0].cycles is the ARM9 timestamp (ARM9 cycles); g_slot[1].cycles the ARM7.
uint64_t           g_sys_timestamp = 0;
constexpr int      kArm9ClockShift = NDS_ARM9_CLOCK_SHIFT;
bool performance_window_active=false;
uint64_t performance_windows=0,performance_fences=0;
constexpr uint64_t kIterCap        = 64;   // system cycles per outer iteration
// Power-on periodic scheduler events in SYSTEM cycles. NextTarget scans RTC,
// SPU and LCD even before their IRQs are enabled. They phase the 64-cycle CPU
// rendezvous grid, so omitting a deadline can move an IPCSYNC write across the
// peer's poll despite each CPU's local instruction timing being exact.
uint64_t next_scheduled_event_time() {
    constexpr uint64_t kLine = 2130;
    constexpr uint64_t kHblankStart = 1584;
    const uint64_t line_base = (g_sys_timestamp / kLine) * kLine;
    const uint64_t pos = g_sys_timestamp - line_base;
    const uint64_t lcd = (pos < kHblankStart) ? (line_base + kHblankStart)
                                               : (line_base + kLine);

    const uint64_t spu = (g_sys_timestamp / 1024u + 1u) * 1024u;

    // RTC ScheduleTimer carries the 33,513,982/32,768 fractional remainder,
    // so deadline N is floor(N*33513982/32768), starting at N=1 (1022).
    constexpr uint64_t kRtcNumerator = 33513982u;
    constexpr uint64_t kRtcDenominator = 32768u;
    uint64_t rtc_n = (g_sys_timestamp * kRtcDenominator) / kRtcNumerator + 1u;
    uint64_t rtc = (rtc_n * kRtcNumerator) / kRtcDenominator;
    while (rtc <= g_sys_timestamp) {
        ++rtc_n;
        rtc = (rtc_n * kRtcNumerator) / kRtcDenominator;
    }
    // NDS_SYNTH_EVENT_US (diagnostic, env-gated, default off): an extra
    // no-op deadline every N microseconds. It exists to measure the pure
    // cost of round fragmentation -- the Wi-Fi US timer schedules a real
    // deadline every 8 us while powered on, and each such deadline splits
    // a ~64-cycle round into a runt. This knob reproduces exactly that
    // fragmentation in any scenario (e.g. an offline bot match) without
    // touching Wi-Fi semantics, so the fragmentation cost can be isolated
    // from the Wi-Fi work itself. Do NOT quantize or drop the real Wi-Fi
    // deadline instead: delaying eventful ticks by even <2 us breaks the
    // local-MP cmd/reply pacing (measured 2026-08-22: 46 -> 19 FPS with
    // half the host's reply waits expiring).
    static const long synth_us = [] {
        const char* v = std::getenv("NDS_SYNTH_EVENT_US");
        return v ? std::strtol(v, nullptr, 10) : 0;
    }();
    uint64_t synth = UINT64_MAX;
    if (synth_us > 0) {
        const uint64_t interval =
            static_cast<uint64_t>(synth_us) * 33513982u / 1000000u;
        synth = ((g_sys_timestamp / interval) + 1u) * interval;
    }
    return std::min(nds_next_system_event_time(),
                    std::min(nds_wifi_next_event_time(),
                             std::min(synth,
                                      std::min(rtc, std::min(spu, lcd)))));
}

bool g_sample_active = false;
bool g_round_active = false;
std::thread::id g_owner_thread;

struct RoundActivityGuard {
    RoundActivityGuard() { g_round_active = true; }
    ~RoundActivityGuard() { g_round_active = false; }
};

void save_current() {
    if (g_cur < 0) return;
    g_slot[g_cur].state = g_cpu;
    g_slot[g_cur].crs_depth = runtime_call_stack_depth();
    const uint32_t* src = runtime_call_stack_data();
    for (uint32_t i = 0; i < g_slot[g_cur].crs_depth; ++i)
        g_slot[g_cur].crs[i] = src[i];
    g_slot[g_cur].deferred_cycles = runtime_deferred_cycles();
}

void switch_to(int cpu) {
    if (g_cur == cpu) return;
    // Placed after the same-CPU early-out: the no-op call is the common case
    // and must not be charged a region boundary.
    NdsEmuScope emu_region(NDS_EMU_CTXSW);
    const auto t0 = g_sample_active ? ProfileClock::now()
                                    : ProfileClock::time_point{};
    ++g_profile.switches;
    nds_headroom_switch();
    if (g_cur >= 0) g_profile.crs_words += runtime_call_stack_depth();
    g_profile.crs_words += g_slot[cpu].crs_depth;
    // Save outgoing: register file AND call-return stack (a preempted
    // spin may be deep in a call chain whose returns must survive).
    save_current();
    g_cpu = g_slot[cpu].state;                       // load incoming
    runtime_call_stack_restore(g_slot[cpu].crs, g_slot[cpu].crs_depth);
    runtime_deferred_cycles_set(g_slot[cpu].deferred_cycles);
    g_nds_active = (cpu == 0) ? NDS_ARM9 : NDS_ARM7;
    g_cur = cpu;
    if (g_sample_active) profile_add(g_profile.switch_ns, t0);
}

// ── Pieces of a round ──────────────────────────────────────────────────
// One round is
//     round_begin, arm9_slice_begin, slice_execute, slice_end, round_finish
// and a slice of either CPU is slice_begin, slice_execute, slice_end. They are
// separate so that a CPU provider whose guest code holds host frames can end
// the current round and begin the next one without leaving those frames.
//
// What an open round and an open slice own is kept in RoundScope and
// SliceScope. The members close in the reverse of their opening order: from
// close() when the piece that ends the round or slice is done, or from the
// destructor when an exception leaves it. Both can be opened again afterwards.
struct PerformanceWindowEnd {
    ~PerformanceWindowEnd() { performance_window_active = false; }
};

struct RoundScope {
    std::optional<NdsHeadroomRound>     headroom;
    std::optional<RoundActivityGuard>   activity;
    std::optional<NdsEmuRound>          emu_round;
    std::optional<PerformanceWindowEnd> window_end;
    bool                     sample = false;   // NDS_PROFILE_SCHED round
    ProfileClock::time_point round_start{};
    ProfileClock::time_point phase_start{};
    uint64_t                 arm9_target = 0;  // ARM9 cycles
    uint64_t NdsSchedulerProfile::RoundEnds::*end = nullptr;    // what it was planned to
    bool                     ran = false;      // the ARM9, in it

    RoundScope() = default;
    RoundScope(const RoundScope&) = delete;
    RoundScope& operator=(const RoundScope&) = delete;
    ~RoundScope() { close(); }
    void close() {
        window_end.reset();
        emu_round.reset();
        activity.reset();
        headroom.reset();
    }
};

struct SliceScope {
    std::optional<NdsEmuScope>             emu_region;
    std::optional<NdsInstructionCountScope> instruction_count;
    uint64_t cap = 0;            // the full slice target in this CPU's cycles
    bool     woke = false;       // this slice ended a guest HALT
    bool     dispatched = false; // guest code ran, so slice_end must settle it

    SliceScope() = default;
    SliceScope(const SliceScope&) = delete;
    SliceScope& operator=(const SliceScope&) = delete;
    ~SliceScope() { close(); }
    void close() {
        instruction_count.reset();
        emu_region.reset();
    }
};

enum class SliceStart {
    ran,       // registers and cap are live; execute, then slice_end
    consumed,  // the time passed without guest code; no slice is open
    stop,      // the CPU is terminally halted; no slice is open
};

// Start a slice of `cpu` for up to `quantum` cycles (its own clock).
SliceStart slice_begin(int cpu, uint32_t quantum, SliceScope& slice) {
    if (g_slot[cpu].halted) return SliceStart::stop;

    // DMA owns the CPU's bus slot while active.  melonDS runs DMA up to the
    // same per-round CPU target and does not execute a guest instruction in
    // that outer iteration even when the transfer completes early.
    if (nds_dma_cpu_stalled(cpu)) {
        switch_to(cpu);
        g_runtime_cycles = g_slot[cpu].cycles;
        const uint64_t cap = g_slot[cpu].cycles + quantum;
        nds_dma_run(cpu, cap);   // timed inside (io.cpp), like every device
#if defined(NDS_ARM9_DYNARMIC)
        if(cpu==1)nds_arm9_native_flush_writes();
#endif
        g_slot[cpu].cycles = g_runtime_cycles;
        return SliceStart::consumed;
    }

    // A guest HALT is not a terminal slot halt. With no enabled interrupt the
    // hardware simply consumes the requested timeline without retiring an
    // instruction. On wake, enter IRQ before the next instruction exactly as
    // ARM::Execute does; ARM7 may wake with IME clear and then resume normally.
    if (nds_cpu_halted(cpu) && !nds_halt_wake_pending(cpu)) {
        g_slot[cpu].cycles += quantum;
        return SliceStart::consumed;
    }
    switch_to(cpu);
    g_runtime_cycles = g_slot[cpu].cycles;
    slice.cap = g_slot[cpu].cycles + quantum;
    slice.dispatched = false;
    // GUEST CODE EXECUTION. This region is the single largest consumer of emu
    // time and the one the old scheduler_arm9_ns conflated with the geometry
    // engine and the ARM9 timer tick. Everything the guest does is inside it:
    // native recompiled bank bodies, the dispatch machinery, the inline bus
    // fast path, and any Tier-3 stretch. TIER3_* and the DISPATCH/BUS
    // breakdowns carve those back out (the first exclusively, the other two as
    // non-additive samples), so what remains is native execution.
    slice.emu_region.emplace(cpu == 0 ? NDS_EMU_EXEC_ARM9 : NDS_EMU_EXEC_ARM7);
    slice.instruction_count.emplace(cpu);
    nds_slice_begin(slice.cap);
    slice.woke = nds_cpu_halted(cpu);
    if (slice.woke) {
        if (cpu == 1) ++g_profile.arm7_wakes;
        nds_cpu_wake(cpu);
    }
    return SliceStart::ran;
}

void (*g_function_run)() = nullptr;     // scheduler_use_function_provider
bool runs_functions(int cpu) { return nds_cpu_executor(cpu) == NdsExecutor::function_native; }

// A slice that guest functions run in. The IRQ that ended a HALT is theirs to
// enter, after the debt of the halt is paid, so that nothing adds to the debt.
void function_slice_begin(SliceScope& slice) {
    g_runtime_cycles += runtime_deferred_cycles_take();
    if (runtime_unwinding()) {
        ++g_nds_function_service.cleared_unwind;
        nds_clear_unwinding();
    }
    slice.dispatched = true;
}

// Run guest code until this slice has to end. A guest spin simply burns the
// quantum and yields — not a fault (the other core may unblock it).
void slice_execute(int cpu, SliceScope& slice) {
    if (runs_functions(cpu)) {
        function_slice_begin(slice);
        g_function_run();
        return;
    }
    const uint64_t cap = slice.cap;
    // The IRQ that ended a HALT is entered before the next instruction.
    if (slice.woke && !(g_cpu.cpsr & CPSR_I_BIT) && nds_irq_pending(cpu))
        runtime_irq(g_cpu.R[15]);

    // runtime_dispatch returns at a natural boundary or a backward-branch
    // slice-yield — in both cases R15 is a dispatch entry, so re-dispatch
    // is clean. Keep stepping until this slice's cycle cap is reached.
    long guard = 0;
    while (g_runtime_cycles < cap && !g_slot[cpu].halted) {
        uint32_t pc = g_cpu.R[15];
        uint32_t t  = (g_cpu.cpsr & CPSR_T_BIT) ? 1u : 0u;
        nds_clear_unwinding();   // a fresh dispatch is a real entry, not an unwind
        ++g_nds_dispatch_stats[cpu & 1].resume_dispatch;
        nds_dispatch_tag(NDS_DISPATCH_CLASS_RESUME);
#if defined(NDS_ARM9_DYNARMIC)
        if (nds_cpu_executor(cpu) != NdsExecutor::jit || !nds_arm9_native_run())
#endif
            runtime_dispatch(pc | t);
        // An exact-index stop reached in Tier 3 may have unwound through a
        // nested static IRQ dispatch. Restore the captured guest state after
        // those host frames return so the observer lands on the true PC.
        nds_restore_unwind_state();
        slice.dispatched = true;
        // slice_end settles these three.
        if (g_nds_terminal || nds_dma_cpu_stalled(cpu) || nds_cpu_halted(cpu))
            break;
        // Debug-server event break: stop this slice at the dispatched-block
        // boundary right after the armed event fired, so run_to_event lands AT
        // the Nth event. The other CPU's slice this round breaks immediately
        // too (flag stays set until run_to_event disarms), so neither core
        // free-runs past the sync point.
        if (nds_event_break_hit()) break;
        // A device write may schedule an earlier system event and shorten the
        // live cap through nds_reschedule_slice().  Stop this dispatch loop at
        // that revised boundary; the scheduler will process/catch up around
        // the event instead of repeatedly redispatching with an expired cap.
        if (nds_slice_over()) break;
        if (++guard > 20'000'000) {     // host-loop backstop
            g_slot[cpu].halted = true;
            g_slot[cpu].reason = "slice guard (no progress)";
            break;
        }
    }
}

// Close the slice: settle why it stopped and store this CPU's clock.
void slice_end(int cpu, SliceScope& slice) {
    // Without a dispatch there is nothing to settle: a wake IRQ that used up
    // the slice leaves its halt or stall for the next slice_begin.
    if (slice.dispatched) {
        if (g_nds_terminal) {
            g_slot[cpu].halted = true;
            g_slot[cpu].reason = g_nds_halt_reason;
        } else if (nds_dma_cpu_stalled(cpu)) {
            // ARM::Execute breaks before committing the instruction that
            // enabled DMA (Halted==2), without snapping to the slice target.
            // Recover that pre-instruction timestamp and carry its full cost
            // until the first instruction after DMA completion.
            const uint64_t enter = nds_dma_entry_cycle(cpu);
            const uint64_t final_cost =
                g_runtime_cycles > enter ? g_runtime_cycles - enter : 0u;
            g_runtime_cycles = enter;
            runtime_deferred_cycles_set(static_cast<uint32_t>(final_cost));
        } else if (nds_cpu_halted(cpu)) {
            // melonDS notices HALT after executing the store, snaps the CPU
            // timestamp to this Execute target, but breaks before committing
            // the instruction's pending ARM::Cycles. Carry that debt across
            // sleep and commit it with the first resumed instruction.
            const uint64_t enter = nds_halt_entry_cycle(cpu);
            const uint64_t final_cost =
                g_runtime_cycles > enter ? g_runtime_cycles - enter : 0u;
            // An exact instruction break truncates melonDS's live ARM target
            // to the pre-instruction timestamp. Normal execution instead
            // snaps to the full slice target. Neither path commits the debt.
            g_runtime_cycles = nds_event_break_hit() ? enter : slice.cap;
            runtime_deferred_cycles_set(static_cast<uint32_t>(final_cost));
        }
    }
    g_slot[cpu].cycles = g_runtime_cycles;
    g_slot[cpu].deferred_cycles = runtime_deferred_cycles();
#if defined(NDS_ARM9_DYNARMIC)
    // ARM7 cannot execute ARM9 native code during its slice. Coalesce its
    // writes, then validate before handing execution back to ARM9. The native
    // entry also validates writes from device work between CPU slices.
    if(cpu==1)nds_arm9_native_flush_writes();
#endif
    slice.close();
}

// A whole slice on a provider that returns from guest code at its end.
void run_slice(int cpu, uint32_t quantum) {
    SliceScope slice;
    if (slice_begin(cpu, quantum, slice) != SliceStart::ran) return;
    slice_execute(cpu, slice);
    slice_end(cpu, slice);
}

#if defined(NDS_OFFLINE_ARM7) || defined(NDS_PLATFORM_EXTENSION)
void advance_offline_services(uint64_t timestamp) {
    NdsEmuScope scope(NDS_EMU_ARM7_SERVICE);
#if defined(NDS_PLATFORM_EXTENSION)
    nds_platform_extension().advance(timestamp);
#else
    nds_offline_arm7_advance(timestamp);
#endif
}
uint64_t offline_services_next_event(uint64_t timestamp) {
#if defined(NDS_PLATFORM_EXTENSION)
    return nds_platform_extension().next_event(timestamp);
#else
    return nds_offline_arm7_next_event(timestamp);
#endif
}

// There is no second instruction stream after the guarded driver takeover.
// LCD edges and real ARM9/device/service events replace the lockstep grid.
uint64_t offline_event_horizon() {
    constexpr uint64_t line_cycles = 2130;
    const uint64_t line_base = (g_sys_timestamp / line_cycles) * line_cycles;
    const uint64_t lcd = line_base +
        (g_sys_timestamp - line_base < 1584 ? 1584 : line_cycles);
    uint64_t target = std::min(lcd, std::min(nds_next_system_event_time(),
        std::min(nds_next_timer_overflow_time_for_cpu(0),
                 offline_services_next_event(g_sys_timestamp))));
    // Capture writes RAM independently of ARM9. Its publication cannot be
    // deferred until a future CPU IO read when direct RAM access is enabled.
    if (nds_spu_read(0x04000508u, 2) & 0x8080u)
        target = std::min(target, (g_sys_timestamp / 1024u + 1u) * 1024u);
    return target;
}

void run_offline_round(bool sample, ProfileClock::time_point round_start) {
    ++g_profile.offline_rounds;
    performance_window_active = true;
    ++performance_windows;
    struct WindowEnd { ~WindowEnd() { performance_window_active = false; } } window_end;
    advance_offline_services(g_sys_timestamp);
    if (nds_powered_off()) {
        g_slot[0].halted = g_slot[1].halted = true;
        g_slot[0].reason = g_slot[1].reason = "power off";
        return;
    }
    auto phase_start = sample ? ProfileClock::now() : ProfileClock::time_point{};
    const uint64_t planned = [] {
        NdsEmuScope scope(NDS_EMU_NEXTEV);
        return offline_event_horizon();
    }();
    if (sample) profile_add(g_profile.next_event_ns, phase_start);
    if (planned <= g_sys_timestamp) {
        g_slot[0].halted = g_slot[1].halted = true;
        g_slot[0].reason = g_slot[1].reason = "expired offline service event";
        return;
    }
    const uint64_t arm9_target = planned << kArm9ClockShift;
    nds_headroom_stage(NDS_HEADROOM_ARM9);
    if (sample) phase_start = ProfileClock::now();
#if defined(NDS_PLATFORM_EXTENSION) && defined(NDS_ARM9_DYNARMIC)
    // Each poll ends a slice, and a title may wait a whole field this way.
    if (g_slot[0].started && !g_slot[0].halted && g_slot[0].cycles < arm9_target &&
        !nds_cpu_halted(0) && !nds_dma_cpu_stalled(0) && !g_slot[0].deferred_cycles &&
        (!nds_irq_pending(0) || (g_cpu.cpsr & CPSR_I_BIT)) && nds_arm9_native_polling())
        g_slot[0].cycles = arm9_target;
#endif
    if (g_slot[0].started && !g_slot[0].halted && g_slot[0].cycles < arm9_target)
        run_slice(0, static_cast<uint32_t>(arm9_target - g_slot[0].cycles));
#if defined(NDS_PLATFORM_EXTENSION)
    if (nds_platform_stopped()) { scheduler_terminal_halt_all(nds_platform_stopped()); return; }
#endif
    nds_tick_timers(0, g_slot[0].cycles);
    nds_gpu3d_run(g_slot[0].cycles);
    if (sample) profile_add(g_profile.arm9_ns, phase_start);
    const uint64_t rendezvous = g_slot[0].cycles >> kArm9ClockShift;
    // Keep the peripheral timeline available to existing observers without
    nds_headroom_stage(NDS_HEADROOM_DEVICES);
    // executing or dispatching any ARM7 instruction.
    g_slot[1].cycles = rendezvous;
    advance_offline_services(rendezvous);
    if (nds_powered_off()) {
        g_slot[0].halted = g_slot[1].halted = true;
        g_slot[0].reason = g_slot[1].reason = "power off";
        g_sys_timestamp = rendezvous;
        return;
    }
    if (sample) phase_start = ProfileClock::now();
    nds_tick_timers(1, rendezvous);
    nds_tick_display(rendezvous);
    nds_tick_spu(rendezvous);
    nds_tick_rtc(rendezvous);
    nds_run_system_events(rendezvous);
    advance_offline_services(rendezvous);
#if defined(NDS_PLATFORM_EXTENSION)
    if (nds_platform_stopped()) scheduler_terminal_halt_all(nds_platform_stopped());
#endif
    if (sample) {
        profile_add(g_profile.devices_ns, phase_start);
        profile_add(g_profile.sampled_round_ns, round_start);
        ++g_profile.sampled_rounds;
        g_sample_active = false;
    }
    g_sys_timestamp = rendezvous;
    if (nds_powered_off()) {
        g_slot[0].halted = g_slot[1].halted = true;
        g_slot[0].reason = g_slot[1].reason = "power off";
    }
    live_overlay_poll();
}
#endif

}  // namespace

void scheduler_init() {
    g_slot[0] = CpuSlot{};
    g_slot[1] = CpuSlot{};
    g_cur = -1;
    g_sys_timestamp = 0;
#if defined(NDS_OFFLINE_ARM7)
    offline_takeover_status.clear();
#endif
    g_owner_thread = std::this_thread::get_id();
    scheduler_profile_reset();
}

void scheduler_reset_cpu(int cpu, uint32_t pc, uint32_t cpsr) {
    std::memset(&g_slot[cpu].state, 0, sizeof(ArmCpuState));
    g_slot[cpu].state.cpsr = cpsr;
    g_slot[cpu].state.R[15] = pc;
    // melonDS ARM::Reset calls JumpTo(ExceptionBase) after zeroing the CPU's
    // pending-cycle accumulator. The first Execute therefore commits one
    // reset-vector pipeline refill before the first guest instruction's own
    // cost (ARM9 BIOS: 16 cycles; ARM7 BIOS: 2). Seed the per-CPU timeline
    // with that same refill so cross-CPU edges start in the same phase.
    g_slot[cpu].cycles = (cpu == 0) ? arm9_refill_cycles(pc)
                                     : arm7_refill_cycles(pc);
    g_slot[cpu].deferred_cycles = 0;
    g_slot[cpu].halted = false;
    g_slot[cpu].reason = nullptr;
    g_slot[cpu].started = true;
}

void scheduler_set_cpu_boot(int cpu, uint32_t entry, uint32_t sp,
                            uint32_t sp_irq, uint32_t sp_svc) {
    const uint32_t cpsr = 0x13u | CPSR_I_BIT | CPSR_F_BIT |
                          ((entry & 1u) ? CPSR_T_BIT : 0u);
    scheduler_reset_cpu(cpu, entry & ~1u, cpsr);
    ArmCpuState& st = g_slot[cpu].state;
    st.R[12] = entry;
    st.R[13] = sp;
    st.R[14] = entry;
    st.banked_sp[ARM_BANK_IRQ] = sp_irq;
    st.banked_sp[ARM_BANK_SUPERVISOR] = sp_svc;
}

void scheduler_set_cpu_registers(int cpu, uint32_t entry, uint32_t sp, uint32_t cpsr) {
    scheduler_reset_cpu(cpu, entry & ~1u, cpsr);
    g_slot[cpu].state.R[13] = sp;
    g_slot[cpu].state.R[14] = entry;
}

namespace {

// Open a round and plan it: device deadlines, idle skip and the ARM9 target.
// Returns false when a build that replaces the ARM7 ran the whole round here.
bool round_begin(RoundScope& round) {
    round.headroom.emplace();
    round.activity.emplace();
#if defined(NDS_OFFLINE_ARM7)
    if (nds_offline_arm7_selected() && !nds_offline_arm7_active()) {
        std::string reason;
        if (nds_offline_arm7_try_takeover(g_sys_timestamp,&reason)) {
            offline_takeover_status="active";
#if defined(NDS_ARM9_DYNARMIC)
            nds_arm7_native_release();
#endif
        } else if (!reason.empty()) offline_takeover_status=std::move(reason);
    }
#endif
    // melonDS-faithful interleave (docs/scheduler_design.md, Commit A). Each
    // outer iteration is capped at kIterCap SYSTEM cycles (or the next scheduled
    // event, whichever is sooner). ARM9 runs FIRST up to its target and may
    // overshoot atomically on its final instruction; ARM7 then CATCHES UP to
    // ARM9's ACTUAL resulting timestamp (run-until->=, not force-equal), so the
    // two timelines stay tightly aligned and cross-CPU writes land in the order
    // real parallel hardware produces. Replaces the fixed 2048/1024 round, whose
    // ~1024-ARM7-cycle within-round lead desynced the IPCSYNC handshake.
    // NOTE: with the current naive cycle model (ARM9 ~1.8 vs melonDS ~6-8
    // cyc/insn) the ARM9 still retires too many instructions per iteration, so
    // the boot is EXPECTED to still deadlock until the ARM9 memory-timing model
    // lands (Commits B-C). Commit A's acceptance is the invariants, not the menu.
    // WHERE the two cores are (pc_profile.h), on its OWN 1-in-31 countdown and
    // sampled BEFORE the emu-attribution round region opens. The first cut
    // rode nds_emu_detail::g_sampling INSIDE the round region, which put the
    // two hash inserts (each a likely cache miss into a 512 KB table) inside
    // SCHED_OTHER on exactly the rounds that bucket is measured -- the
    // gated-on-the-sampler bias emu_profile.h exists to avoid. Measured on the
    // Kanden A/B: sched_other 0.59 -> 0.88 ms/f, pure artifact. Out here the
    // real cost (~10 us/s) sits in no bucket and surfaces only as emu_attrib
    // residual, which is where unattributed machinery belongs.
    //
    // The live register file is authoritative for whichever CPU is currently
    // loaded; g_slot[cpu].state is only refreshed at a context switch, so for
    // that core the slot copy is up to a round stale and would pile the
    // histogram onto the last switch point.
    {
        static uint64_t pc_note_counter = 0;
        if (nds_pc_detail::g_enabled && (pc_note_counter++ % 31u) == 0u) {
            nds_pc_profile_note(0, g_cur == 0 ? g_cpu.R[15]
                                              : g_slot[0].state.R[15]);
            nds_pc_profile_note(1, g_cur == 1 ? g_cpu.R[15]
                                              : g_slot[1].state.R[15]);
        }
    }
    // Opens the emu-attribution round (emu_profile.h). Its self time is
    // NDS_EMU_SCHED_OTHER -- the interleave machinery below that is not one of
    // the named phases. Owned by RoundScope because of the power-off early
    // return in round_finish, which must not leave the region open. Opened AFTER
    // the PC note above so the histogram's cost can never be charged to
    // SCHED_OTHER.
    round.emu_round.emplace();
    const uint64_t modulus = profile_modulus();
    const bool sample = modulus && ((g_profile_rounds++ % modulus) == 0u);
    g_sample_active = sample;
    round.sample = sample;
    round.round_start = sample ? ProfileClock::now()
                               : ProfileClock::time_point{};
    round.phase_start = round.round_start;

#if defined(NDS_PLATFORM_EXTENSION)
    // The platform answers for the ARM7 side; no second instruction stream.
    run_offline_round(sample, round.round_start);
    return false;
#elif defined(NDS_OFFLINE_ARM7)
    if (nds_offline_arm7_active()) {
        run_offline_round(sample, round.round_start);
        return false;
    }
#endif

    const uint64_t quantum=nds_native_event_quantum(
        nds_performance_execution()&&nds_native_options().events&&g_slot[0].started&&g_slot[1].started,
        nds_cpu_halted(1),nds_halt_wake_pending(1),
        nds_dma_cpu_stalled(0)||nds_dma_cpu_stalled(1),nds_gxfifo_stalled());
    performance_window_active=quantum>kIterCap;
    if(performance_window_active)++performance_windows;
    round.window_end.emplace();
    uint64_t planned = g_sys_timestamp + quantum;
    if(performance_window_active)planned=std::min(planned,nds_next_timer_overflow_time());
    // Five deadline computations, one of them a 64-bit divide pair with a
    // fixup loop, every round. Cheap per call and expensive per second: the
    // exact kind of cost that only a partition makes visible.
    const uint64_t ev = [] {
        NdsEmuScope emu_region(NDS_EMU_NEXTEV);
        return next_scheduled_event_time();
    }();
    round.end = &NdsSchedulerProfile::RoundEnds::limit;
    // Idle fast-forward: with both CPUs guest-halted, no wake pending and no
    // DMA owning a bus, no instruction can retire before the next scheduled
    // event — jump the rendezvous straight to it instead of grinding
    // kIterCap-cycle rounds through the wait. Every wake source is a
    // scheduled deadline (display/SPU/RTC/wifi via next_scheduled_event_time,
    // card/SPI/div/sqrt via nds_next_system_event_time) except the catch-up
    // timers, which contribute their next overflow here. All device ticks are
    // absolute-timestamp catch-up, so one large step and many small steps
    // produce identical state at the deadline.
    if (g_slot[0].started && g_slot[1].started &&
        !g_slot[0].halted && !g_slot[1].halted &&
        nds_cpu_halted(0) && !nds_halt_wake_pending(0) &&
        nds_cpu_halted(1) && !nds_halt_wake_pending(1) &&
        !nds_dma_cpu_stalled(0) && !nds_dma_cpu_stalled(1)) {
        const uint64_t tov = nds_next_timer_overflow_time();
        uint64_t wake;
        if (ev <= tov) {
            wake = ev;
        } else {
            // A timer overflow is not a scheduled event: on the incremental
            // grid its IRQ becomes visible at the first kIterCap step AT or
            // AFTER the overflow (the catch-up tick at that rendezvous raises
            // it), or at the next scheduled event when that event snaps into
            // the same step. Jump to exactly that instant — anything finer
            // would deliver the IRQ earlier than the non-jumping scheduler
            // (and the melonDS oracle) and shift the woken CPU's timeline.
            const uint64_t steps =
                (tov - g_sys_timestamp + kIterCap - 1u) / kIterCap;
            const uint64_t grid = g_sys_timestamp + steps * kIterCap;
            wake = (ev < grid + 8u) ? ev : grid;
        }
        if (wake > planned) {
            planned = wake;
            round.end = &NdsSchedulerProfile::RoundEnds::timer;
        }
    }
    if (sample) profile_add(g_profile.next_event_ns, round.phase_start);
    // melonDS deliberately snaps to an event up to seven cycles beyond the
    // normal 64-cycle cap (kIterationCycleMargin=8).
    if (ev < planned + 8u) {
        planned = ev;
        round.end = &NdsSchedulerProfile::RoundEnds::deadline;
    }

    // ARM9 first, to its target in ARM9 cycles; do NOT clamp its overshoot.
    round.arm9_target = planned << kArm9ClockShift;
    nds_headroom_stage(NDS_HEADROOM_ARM9);
    if (sample) round.phase_start = ProfileClock::now();
    return true;
}

// The ARM9 slice of an interleaved round, up to `target` in ARM9 cycles.
SliceStart arm9_slice_begin(uint64_t target, SliceScope& slice) {
    if (g_slot[0].halted) return SliceStart::stop;
    if (!g_slot[0].started || g_slot[0].cycles >= target)
        return SliceStart::consumed;
    if (nds_gxfifo_stalled()) {
        // GXFIFO stall owns the ARM9: its timestamp advances by the
        // geometry engine's pending cycle debt (capped at the target)
        // instead of executing; the Run() in round_finish then drains commands
        // at that time. melonDS NDS::RunSystem CPUStop_GXStall branch.
        const uint64_t debt =
            static_cast<uint64_t>(nds_gpu3d_cycles_to_run())
            << kArm9ClockShift;
        g_slot[0].cycles = std::min(target, g_slot[0].cycles + debt);
        // Exact count, no timing: the branch itself is two loads and a
        // min. What it means is that this round retired NO ARM9
        // instruction because the geometry engine owed cycles, so a rise
        // here explains an EXEC_ARM9 fall without a workload change --
        // the confound that would otherwise read as "the CPU got faster".
        nds_emu_note_gxstall_round();
        return SliceStart::consumed;
    }
    return slice_begin(0, static_cast<uint32_t>(target - g_slot[0].cycles), slice);
}

// Everything after the ARM9 slice: its timers and the geometry engine, the ARM7
// catch-up, the devices and the system timestamp. Closes the round.
void round_finish(RoundScope& round) {
    struct Close { RoundScope& round; ~Close() { round.close(); } } close{round};
    const bool sample = round.sample;
    if (g_slot[0].cycles > round.arm9_target) {
        ++g_profile.arm9_slices_late;
        g_profile.arm9_cycles_late += g_slot[0].cycles - round.arm9_target;
    } else if (g_slot[0].cycles < round.arm9_target) {
        ++g_profile.arm9_slices_early;
        g_profile.arm9_cycles_early += round.arm9_target - g_slot[0].cycles;
    }
    if (round.ran) {
        if (nds_cpu_halted(0) || nds_dma_cpu_stalled(0))
            round.end = &NdsSchedulerProfile::RoundEnds::stopped;
        else if (nds_slice_limit() < round.arm9_target)
            round.end = &NdsSchedulerProfile::RoundEnds::shortened;
    }
    ++((round.ran ? g_profile.rounds_run : g_profile.rounds_waited).*round.end);
    nds_tick_timers(0, g_slot[0].cycles);
    // Geometry engine catch-up to the ARM9's actual timestamp, after its
    // timers exactly as melonDS orders RunTimers(0); GPU.GPU3D.Run().
    nds_gpu3d_run(g_slot[0].cycles);
    if (sample) profile_add(g_profile.arm9_ns, round.phase_start);
    nds_headroom_stage(NDS_HEADROOM_ARM7);

    // Rendezvous = ARM9's ACTUAL (possibly overshot) timestamp, normalized to
    // system cycles. The ARM7 catches up to THIS, not to `planned`.
    const uint64_t rendezvous = g_slot[0].cycles >> kArm9ClockShift;

    // ARM7 catches up to the rendezvous (run-until->=; it too may overshoot its
    // final instruction). Bail if it makes no progress (terminally halted or a
    // debug/insn break is armed) to avoid a busy spin.
    if (sample) round.phase_start = ProfileClock::now();
    while (g_slot[1].started && !g_slot[1].halted &&
           !nds_event_break_hit() && g_slot[1].cycles < rendezvous) {
        const uint64_t before = g_slot[1].cycles;
        // A guest-halted ARM7 goes through run_slice like every other state:
        // its halt branch consumes the whole quantum in one step, which is
        // exactly melonDS ARMv4::Execute (ARM.cpp: `NDS.ARM7Timestamp =
        // NDS.ARM7Target; return;` for Halted==1 with no HaltInterrupted).
        // RunTimers(1) then runs ONCE at that target, so a timer overflow that
        // lands mid-round becomes visible to the halted core only AT the
        // rendezvous.
        //
        // beads-yjp.48: 62dbbc7 shortened this loop's target for a halted ARM7
        // to nds_next_timer_overflow_time_for_cpu(1) and ticked the timers
        // there, delivering the overflow IRQ at the exact overflow cycle
        // INSIDE the round. That woke the ARM7 up to one rendezvous early and
        // shifted its whole timeline: G1 calibration_save's first divergence
        // was ARM7 retired-instruction ordinal 2849672 leaving HALT at
        // cyc7=5087805 against the oracle's 5087820 (ARM7 Timer3, IE7=0x40,
        // was the only enabled wake source), which surfaced downstream as an
        // SPU output mismatch at audio frame 17402. The whole-console idle
        // fast-forward above may still skip ahead because it snaps a timer
        // overflow to the kIterCap rendezvous grid; this per-CPU catch-up loop
        // has no such grid to snap to, so it must not shorten at all.
        const uint64_t remaining = rendezvous - g_slot[1].cycles;
        const uint32_t quantum = remaining > UINT32_MAX
            ? UINT32_MAX
            : static_cast<uint32_t>(remaining);
        run_slice(1, quantum);
        nds_tick_timers(1, g_slot[1].cycles);
        if (g_slot[1].cycles == before) break;
    }
    if (sample) profile_add(g_profile.arm7_ns, round.phase_start);
    nds_headroom_stage(NDS_HEADROOM_DEVICES);

    // PowerMan register 0 bit 6 stops the entire console immediately from the
    // ARM7 SPI write. melonDS exits RunFrame without running any later system
    // event at this rendezvous. ARM9 has already executed first for this outer
    // iteration, so retain both live timestamps and terminate both slots here.
    if (nds_powered_off()) {
        g_slot[0].halted = true;
        g_slot[1].halted = true;
        g_slot[0].reason = "power off";
        g_slot[1].reason = "power off";
        g_sys_timestamp = rendezvous;
        return;
    }

    if (sample) round.phase_start = ProfileClock::now();
    if (sample) {
        auto t = round.phase_start;
        nds_tick_display(rendezvous);
        profile_add(g_profile.display_ns, t);
        t = ProfileClock::now();
        nds_tick_spu(rendezvous);
        profile_add(g_profile.spu_ns, t);
        t = ProfileClock::now();
        nds_wifi_run_events(rendezvous);
        profile_add(g_profile.wifi_ns, t);
        t = ProfileClock::now();
        nds_tick_rtc(rendezvous);
        profile_add(g_profile.rtc_ns, t);
        t = ProfileClock::now();
        nds_run_system_events(rendezvous);
        profile_add(g_profile.sysev_ns, t);
    } else {
        nds_tick_display(rendezvous);
        nds_tick_spu(rendezvous);
        nds_wifi_run_events(rendezvous);
        nds_tick_rtc(rendezvous);
        nds_run_system_events(rendezvous);
    }
    if (sample) {
        profile_add(g_profile.devices_ns, round.phase_start);
        profile_add(g_profile.sampled_round_ns, round.round_start);
        ++g_profile.sampled_rounds;
        g_sample_active = false;
    }

    // melonDS overwrites its local target with ARM9Timestamp>>shift before
    // ARM7 catch-up, then RunSystem(target) advances SysTimestamp to that
    // ACTUAL normalized rendezvous (including one-instruction overshoot).
    g_sys_timestamp = rendezvous;
    live_overlay_poll();
    // run_due_system_events(rendezvous);  // Commit B+
}

}  // namespace

uint32_t g_nds_function_depth = 0;
SchedulerFunctionCounters g_nds_function_service{};
void scheduler_use_function_provider(void (*run)()) { g_function_run = run; }

namespace {
// The scheduler_run_until that is running, for the service inside it.
struct UntilRun {
    RoundScope round;
    SliceScope slice;
    bool (*const after_round)(void* state);
    void* const state;
    bool closed = false;        // the service ended the last round
    SchedulerStop stop = SchedulerStop::until;
    UntilRun* const outer = std::exchange(g_until, this);
    static UntilRun* g_until;

    UntilRun(bool (*after)(void*), void* s) : after_round(after), state(s) {}
    ~UntilRun() { g_until = outer; }
    // After each round. True when the run ends.
    bool done() {
        if (after_round(state)) stop = SchedulerStop::until;
        else if (g_slot[0].halted) stop = SchedulerStop::arm9_halted;
        else return false;
        return true;
    }
};
UntilRun* UntilRun::g_until = nullptr;
}  // namespace

FnLeave scheduler_service_arm9() {
    UntilRun& run = *UntilRun::g_until;
    const uint32_t sp = g_cpu.R[13];
    slice_end(0, run.slice);
    for (;;) {
        round_finish(run.round);
        if (run.done()) {
            run.closed = true;
            return run.stop == SchedulerStop::until ? FnLeave::limit_reached : FnLeave::cpu_halted;
        }
        if (!round_begin(run.round)) { run.round.close(); continue; }
        run.round.ran = arm9_slice_begin(run.round.arm9_target, run.slice) == SliceStart::ran;
        if (run.round.ran) break;
    }
    // slice_begin has loaded the ARM9 again; nothing is put back by hand.
    function_slice_begin(run.slice);
    if (g_cur != 0 || g_nds_active != NDS_ARM9 || g_cpu.R[13] != sp) {
        ++g_nds_function_service.failed_asserts;
        nds_halt("the ARM9 did not come back from its round");
    }
    return FnLeave::none;
}

SchedulerStop scheduler_run_until(bool (*after_round)(void* state), void* state) {
    UntilRun run(after_round, state);
    RoundScope& round = run.round;
    SliceScope& slice = run.slice;
    for (;;) {
        if (round_begin(round)) {
            round.ran = arm9_slice_begin(round.arm9_target, slice) == SliceStart::ran;
            if (round.ran) {
                slice_execute(0, slice);
                if (run.closed) return run.stop;
                slice_end(0, slice);
            }
            round_finish(round);
        } else {
            round.close();
        }
        if (run.done()) return run.stop;
    }
}

void scheduler_run_round() {
    auto one_round = [] { return true; };
    scheduler_run_until(one_round);
}

bool scheduler_performance_window() { return performance_window_active; }

void scheduler_performance_io_fence() {
    if(performance_window_active&&g_nds_active==NDS_ARM9) {
        ++performance_fences;
        nds_reschedule_slice((g_runtime_cycles+(1u<<kArm9ClockShift)-1u)>>kArm9ClockShift);
    }
}

const char* scheduler_offline_takeover_status() {
#if defined(NDS_OFFLINE_ARM7)
    return offline_takeover_status.c_str();
#else
    return "not compiled";
#endif
}
void scheduler_performance_window_counts(uint64_t* windows,uint64_t* fences) {
    *windows=performance_windows;*fences=performance_fences;
}

void scheduler_terminal_halt_all(const char* reason) {
    g_slot[0].halted = true;
    g_slot[1].halted = true;
    g_slot[0].reason = reason;
    g_slot[1].reason = reason;
}

void scheduler_profile_reset() {
    g_profile = NdsSchedulerProfile{};
    g_profile_rounds = 0;
}

void scheduler_profile(NdsSchedulerProfile* out) {
    if (!out) return;
    *out = g_profile;
    out->rounds = g_profile_rounds;
}

void scheduler_debug_state(NdsSchedulerDebugState* out) {
    if (!out) return;
    *out = NdsSchedulerDebugState{};
    for (int cpu = 0; cpu < 2; ++cpu) {
        out->started[cpu] = g_slot[cpu].started ? 1 : 0;
        out->terminal_halted[cpu] = g_slot[cpu].halted ? 1 : 0;
        out->guest_halted[cpu] = nds_cpu_halted(cpu) ? 1 : 0;
        out->halt_wake_pending[cpu] = nds_halt_wake_pending(cpu) ? 1 : 0;
        out->dma_stalled[cpu] = nds_dma_cpu_stalled(cpu) ? 1 : 0;
        out->cycles[cpu] = g_slot[cpu].cycles;
        out->halt_reason[cpu] = g_slot[cpu].reason ? g_slot[cpu].reason : "";
    }
    out->system_timestamp = g_sys_timestamp;
#if defined(NDS_OFFLINE_ARM7)
    if (nds_offline_arm7_active()) {
        out->next_event_timestamp = offline_event_horizon();
        out->next_timer_overflow = nds_next_timer_overflow_time_for_cpu(0);
        return;
    }
#endif
    out->next_event_timestamp = next_scheduled_event_time();
    out->next_timer_overflow = nds_next_timer_overflow_time();
}

SchedResult scheduler_run(uint64_t budget) {
    // ARM9 issues ~2 cycles per ARM7 cycle (67 vs 33 MHz). The quantum is
    // a balance: small enough that a polled IPCSYNC/FIFO write by one core
    // is seen by the other promptly, large enough to amortize the
    // context-switch (state + call-return-stack save/restore).
    uint64_t rounds = 0;
    uint64_t last9 = 0, stall = 0;
    const auto within_budget = [&] {
        return g_slot[0].cycles < budget &&
               !(g_slot[0].halted && g_slot[1].halted);
    };
    bool more = within_budget();
    auto after_round = [&] {
        ++rounds;
        // Diagnostic: if ARM9 stops advancing for many rounds while ARM7
        // keeps running, report and stop (a cross-CPU wait isn't resolving).
        if (g_slot[0].cycles == last9) {
            if (++stall == 2000000u) {
                std::fprintf(stderr, "[sched] ARM9 stalled %llu rounds: "
                    "ARM9 pc=0x%08X cyc=%llu halt=%d | ARM7 pc=0x%08X cyc=%llu halt=%d\n",
                    (unsigned long long)stall, g_slot[0].state.R[15],
                    (unsigned long long)g_slot[0].cycles, g_slot[0].halted,
                    g_slot[1].state.R[15], (unsigned long long)g_slot[1].cycles,
                    g_slot[1].halted);
                more = false;
                return true;
            }
        } else { stall = 0; last9 = g_slot[0].cycles; }
        more = within_budget();
        return !more;
    };
    // Again after a halt of the ARM9 alone: the ARM7 keeps its rounds up to the
    // stall limit.
    while (more) scheduler_run_until(after_round);
    // Park final live state back into its slot.
    save_current();

    SchedResult r{};
    for (int c = 0; c < 2; ++c) {
        r.halted[c] = g_slot[c].halted;
        r.reason[c] = g_slot[c].reason;
        r.cycles[c] = g_slot[c].cycles;
    }
    r.rounds = rounds;
    return r;
}

const ArmCpuState& scheduler_cpu_state(int cpu) {
    save_current();
    return g_slot[cpu].state;
}

uint64_t scheduler_cpu_cycles(int cpu) {
    return g_slot[cpu & 1].cycles;
}

uint64_t scheduler_system_timestamp() { return g_sys_timestamp; }
uint64_t scheduler_next_event_timestamp() {
#if defined(NDS_OFFLINE_ARM7)
    if (nds_offline_arm7_active()) return offline_event_horizon();
#endif
    return next_scheduled_event_time();
}
bool scheduler_cpu_terminal_halted(int cpu) { return g_slot[cpu & 1].halted; }
const char* scheduler_cpu_halt_reason(int cpu) {
    return g_slot[cpu & 1].reason ? g_slot[cpu & 1].reason : "";
}

bool scheduler_savestate_quiescent() {
    return std::this_thread::get_id() == g_owner_thread && !g_round_active &&
           g_nds_function_depth == 0u;
}

bool scheduler_savestate_begin() {
    // Transactions are synchronous on the scheduler owner. Rejecting every
    // other thread avoids a check-then-race without charging a mutex/atomic
    // exchange to every 64-cycle scheduler round.
    return scheduler_savestate_quiescent();
}

void scheduler_savestate_end() {}

bool scheduler_savestate_export(NdsSchedulerSaveState* out) {
    if (!out) return false;
    save_current();
    *out = NdsSchedulerSaveState{};
    for (int cpu = 0; cpu < 2; ++cpu) {
        out->cpu[cpu] = g_slot[cpu].state;
        out->crs_depth[cpu] = g_slot[cpu].crs_depth;
        out->deferred_cycles[cpu] = g_slot[cpu].deferred_cycles;
        out->cycles[cpu] = g_slot[cpu].cycles;
        out->started[cpu] = g_slot[cpu].started ? 1u : 0u;
        out->terminal_halted[cpu] = g_slot[cpu].halted ? 1u : 0u;
        std::memcpy(out->crs[cpu], g_slot[cpu].crs,
                    sizeof(out->crs[cpu]));
    }
    out->system_timestamp = g_sys_timestamp;
    return true;
}

bool scheduler_savestate_import(const NdsSchedulerSaveState& in,
                                std::string* error) {
    for (int cpu = 0; cpu < 2; ++cpu) {
        if (in.crs_depth[cpu] > NDS_RUNTIME_CALL_STACK_CAPACITY) {
            if (error) *error = "savestate call-return stack depth is invalid";
            return false;
        }
        g_slot[cpu] = CpuSlot{};
        g_slot[cpu].state = in.cpu[cpu];
        g_slot[cpu].crs_depth = in.crs_depth[cpu];
        g_slot[cpu].deferred_cycles = in.deferred_cycles[cpu];
        g_slot[cpu].cycles = in.cycles[cpu];
        g_slot[cpu].started = in.started[cpu] != 0;
        g_slot[cpu].halted = in.terminal_halted[cpu] != 0;
        g_slot[cpu].reason = g_slot[cpu].halted ? "savestate terminal halt"
                                                : nullptr;
        std::memcpy(g_slot[cpu].crs, in.crs[cpu], sizeof(g_slot[cpu].crs));
    }
    g_sys_timestamp = in.system_timestamp;
    g_cur = -1;
    runtime_call_stack_restore(nullptr, 0);
    runtime_deferred_cycles_set(0);
    return true;
}
