// function_attention_test.cpp -- fn_attention and fn_publish_limit: what each
// condition does, in which order, and that the unwind flag plays no part. The
// runner is a recorder; CP15, bus, banked registers and IRQ entry are real.
#include "function_attention.h"

#include "execution_model.h"
#include "io.h"
#include "runtime_arm.h"
#include "state.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
int failures = 0;
std::string context;
void check(bool ok, const std::string& what) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s: %s\n", context.c_str(), what.c_str());
}
bool halted[2], stalled[2], event_break;
std::vector<uint32_t> accepted;   // return address of each IRQ
}  // namespace

bool nds_cpu_halted(int cpu) { return halted[cpu]; }
bool nds_dma_cpu_stalled(int cpu) { return stalled[cpu]; }
bool nds_event_break_hit() { return event_break; }
uint32_t nds_irq_pending(int cpu) { return g_nds_irq_pending_cache[cpu]; }
void nds_note_irq_accept(int, uint32_t pc) { accepted.push_back(pc); }

namespace {
constexpr uint32_t kCode = 0x02004000u, kBound = 0x02005000u;
constexpr uint32_t kSvc = 0x13u, kIrq = 0x12u, kSys = 0x1Fu;
constexpr uint64_t kCap = 5000u, kNextCap = 9000u;

struct Recorder : FnRunner {
    std::string log;
    std::vector<FnStop> stops;
    std::vector<uint32_t> vectors;
    std::function<FnLeave()> on_service = [] { return FnLeave::none; };
    std::function<bool(const NdsCodeNotices&)> on_code = [](const NdsCodeNotices&) { return false; };
    std::function<FnLeave()> on_irq;

    FnLeave service() override { log += 's'; return on_service(); }
    bool code_changed(const NdsCodeNotices& n) override {
        log += 'c';
        check(!nds_page_tables_stale(g_nds_active), "tables are rebuilt before the comparison");
        return on_code(n);
    }
    FnLeave run_irq(const FnStop& stop) override {
        log += 'i';
        stops.push_back(stop);
        vectors.push_back(g_cpu.R[15]);
        check((g_cpu.cpsr & 0xFFu) == 0xD2u, "the IRQ is entered");
        return on_irq ? on_irq() : handled();
    }
    // An ordinary handler: acknowledge, then subs pc,lr,#4.
    static FnLeave handled() {
        g_nds_irq_pending_cache[g_nds_active] = 0u;
        runtime_exception_return(g_cpu.R[14] - 4u);
        return FnLeave::none;
    }
};

// A CPU in the middle of a slice with nothing due.
void calm(NdsCpu cpu) {
    halted[0] = halted[1] = stalled[0] = stalled[1] = event_break = false;
    g_nds_insn_stop = false;
    g_nds_irq_pending_cache[0] = g_nds_irq_pending_cache[1] = 0u;
    accepted.clear();
    g_nds_active = cpu;
    g_cpu = {};
    g_cpu.cpsr = 0x60000000u | kSys;
    for (uint32_t r = 0; r < 15u; ++r) g_cpu.R[r] = 0x100u + r;
    g_cpu.R[15] = kCode + 8u;
    g_cpu.banked_sp[ARM_BANK_IRQ] = 0x03807F80u;
    nds_page_tables_refresh(cpu);
    nds_take_code_notices();
    runtime_deferred_cycles_set(0u);
    g_runtime_cycles = 1000u;
    nds_slice_begin(kCap);
}
FnLeave next_slice() {
    halted[g_nds_active] = stalled[g_nds_active] = false;
    nds_slice_begin(kNextCap);
    if (g_runtime_cycles >= kNextCap) g_runtime_cycles = kNextCap - 1u;
    return FnLeave::none;
}

// Asks twice, as a body does, with the unwind flag both ways.
struct Outcome {
    FnAttention first, last;
};
Outcome ask(Recorder& runner, uint8_t flag = 0u) {
    g_nds_unwinding = flag;
    Outcome out;
    const ArmCpuState before = g_cpu;
    const uint64_t cycles = g_runtime_cycles;
    out.first = out.last = fn_attention(runner, false);
    if (out.first.action == FnAttention::need_state) {
        check(std::memcmp(&before, &g_cpu, sizeof(before)) == 0 && cycles == g_runtime_cycles &&
              runner.log.find_first_of("si") == std::string::npos,
              "nothing happens before the state is published");
        out.last = fn_attention(runner, true);
        check(out.last.action != FnAttention::need_state, "the second answer is final");
    }
    check(g_nds_unwinding == flag, "the unwind flag is untouched");
    return out;
}
bool goes_on(const FnAttention& a) { return a.action == FnAttention::go_on && a.reason == FnLeave::none; }
bool leaves(const FnAttention& a, FnLeave why) { return a.action == FnAttention::leave && a.reason == why; }

void write_bound_page() { bus_write_u32(kBound, 0xE1A00000u); }

// Row 1. Everything else is due as well; none of it may happen.
void debug_and_exception() {
    for (int kind = 0; kind < 3; ++kind) {
        Recorder r;
        const auto all = [&] {
            halted[g_nds_active] = stalled[g_nds_active] = true;
            write_bound_page();
            g_runtime_cycles = kCap;
            g_nds_irq_pending_cache[g_nds_active] = 1u;
        };
        all();
        if (kind == 0) event_break = true;
        else if (kind == 1) g_nds_insn_stop = true;
        else try { throw std::runtime_error("device"); } catch (...) { fn_store_exception(); }
        const Outcome out = ask(r, kind & 1);
        const FnLeave why = kind == 2 ? FnLeave::exception : FnLeave::debug_stop;
        check(out.first.action == FnAttention::leave && leaves(out.last, why) && r.log.empty(),
              "row 1 leaves at once");
        check(fn_leave_is_exit(why), "to the scheduler");
        check(!fn_publish_limit() && !g_nds_fast_limit, "and publishes nothing");
        if (kind == 2) {
            // The first exception is the one that is thrown again.
            try { throw std::logic_error("later"); } catch (...) { fn_store_exception(); }
            bool caught = false;
            try { fn_rethrow_exception(); } catch (const std::runtime_error& e) {
                caught = std::string(e.what()) == "device";
            }
            check(caught && !fn_exception_stored(), "the stored exception");
            fn_rethrow_exception();
        }
        calm(g_nds_active);
    }
}

// Row 2.
void sleep() {
    for (int kind = 0; kind < 3; ++kind) {
        const NdsCpu cpu = g_nds_active;
        const auto due = [&] {
            if (kind == 0) halted[cpu] = true;
            else if (kind == 1) stalled[cpu] = true;
            else nds_halt("test");
            g_nds_irq_pending_cache[cpu] = 1u;
            write_bound_page();
        };
        due();
        halted[1 - cpu] = stalled[1 - cpu] = true;    // the other CPU does not matter
        Recorder r;
        r.on_service = next_slice;
        Outcome out = ask(r, kind & 1);
        check(out.first.action == FnAttention::need_state && goes_on(out.last), "row 2 goes on");
        check(r.log == "sci", "service first, then the code, then the IRQ, not " + r.log);
        check(g_nds_fast_limit == kNextCap, "limit of the new slice");
        calm(cpu);

        due();
        Recorder stop;
        stop.on_service = [] { return FnLeave::cpu_halted; };
        out = ask(stop);
        check(leaves(out.last, FnLeave::cpu_halted) && stop.log == "s" && accepted.empty(),
              "row 2 passes the reason on");
        calm(cpu);
    }
}

// Row 3.
void code() {
    const NdsCpu cpu = g_nds_active;
    Recorder r;
    bus_fast_refresh();
    check(nds_page_tables_stale(cpu), "stale");
    r.on_code = [](const NdsCodeNotices& n) { check(n.remapped, "remap noted"); return false; };
    Outcome out = ask(r);
    check(goes_on(out.first) && r.log == "c" && !nds_page_tables_stale(cpu),
          "a remap needs no published state");
    calm(cpu);

    write_bound_page();
    g_runtime_cycles = kCap;
    g_nds_irq_pending_cache[cpu] = 1u;
    Recorder same;
    same.on_code = [](const NdsCodeNotices& n) {
        check(n.written.size() == 1u && n.written[0].cell == bus_page_cell(9, kBound), "the page");
        return false;
    };
    same.on_service = next_slice;
    out = ask(same, 1u);
    check(goes_on(out.last) && same.log == "csi", "unchanged code: slice end, then IRQ, not " + same.log);
    calm(cpu);

    write_bound_page();
    g_runtime_cycles = kCap;
    g_nds_irq_pending_cache[cpu] = 1u;
    Recorder changed;
    changed.on_code = [](const NdsCodeNotices&) { return true; };
    out = ask(changed);
    check(leaves(out.first, FnLeave::code_changed) && changed.log == "c" &&
          !fn_leave_is_exit(FnLeave::code_changed), "changed code unwinds before the rest");
    calm(cpu);

    // Changed functions only: looked at, though nothing dropped the limit.
    nds_mark_code_page(bus_page_cell(9, kBound), kNdsCodeDifferent);
    write_bound_page();
    Recorder later;
    out = ask(later);
    check(goes_on(out.first) && later.log == "c", "a page with changed functions only");
    nds_mark_code_page(bus_page_cell(9, kBound), kNdsCodeBound);
    calm(cpu);
}

// Row 4.
void slice_end() {
    const NdsCpu cpu = g_nds_active;
    for (uint64_t cycles : {kCap, kCap + 3u}) {
        g_runtime_cycles = cycles;
        g_nds_irq_pending_cache[cpu] = 1u;
        Recorder r;
        r.on_service = next_slice;
        const Outcome out = ask(r);
        check(out.first.action == FnAttention::need_state && goes_on(out.last) && r.log == "si" &&
              g_nds_fast_limit == kNextCap, "slice end, then the IRQ, not " + r.log);
        calm(cpu);
    }
    g_runtime_cycles = kCap;
    Recorder twice;
    int rounds = 0;
    twice.on_service = [&] {
        if (++rounds == 2) return next_slice();
        nds_slice_begin(g_runtime_cycles);   // over at once
        return FnLeave::none;
    };
    check(goes_on(ask(twice).last) && twice.log == "ss", "until a slice has time");
    calm(cpu);
    g_runtime_cycles = kCap;
    Recorder done;
    done.on_service = [] { return FnLeave::limit_reached; };
    check(leaves(ask(done).last, FnLeave::limit_reached) && fn_leave_is_exit(FnLeave::limit_reached),
          "limit reached");
    calm(cpu);
}

// Row 5.
void irq() {
    const NdsCpu cpu = g_nds_active;
    const uint32_t vector = cpu == NDS_ARM9 ? 0xFFFF0018u : 0x18u;
    for (bool thumb : {false, true}) {
        if (thumb) g_cpu.cpsr |= CPSR_T_BIT;
        const ArmCpuState before = g_cpu;
        g_nds_irq_pending_cache[cpu] = 1u;
        Recorder r;
        int left = 2;                            // still pending after the first
        r.on_irq = [&] {
            Recorder::handled();
            if (--left) g_nds_irq_pending_cache[cpu] = 1u;
            return FnLeave::none;
        };
        const Outcome out = ask(r, thumb);
        check(out.first.action == FnAttention::need_state && goes_on(out.last) && r.log == "ii",
              "two IRQs in a row, not " + r.log);
        const FnStop stop{(kCode + 8u) | (thumb ? 1u : 0u), before.R[13], kSys};
        check(r.stops.size() == 2u && r.stops[0] == stop && r.stops[1] == stop &&
              fn_position() == stop, "the stop is the interrupted place, before the bank switch");
        check(r.vectors == std::vector<uint32_t>{vector, vector} &&
              accepted == std::vector<uint32_t>{kCode + 8u, kCode + 8u}, "entered at the vector");
        check(g_cpu.cpsr == before.cpsr && g_nds_fast_limit == kCap, "back, with a limit");
        calm(cpu);
    }

    g_nds_irq_pending_cache[cpu] = 1u;
    Recorder away;
    away.on_irq = [] { return FnLeave::thread_switch; };
    check(leaves(ask(away).last, FnLeave::thread_switch) &&
          !fn_leave_is_exit(FnLeave::thread_switch), "a handler that switches threads unwinds");
    calm(cpu);

    // A tick from a hook: only existing providers take the IRQ inside it.
    g_nds_irq_pending_cache[cpu] = 1u;
    runtime_clear_fast_limit();
    g_nds_cpu_executor[cpu] = NdsExecutor::function_native;
    runtime_tick(3u);
    g_nds_cpu_executor[cpu] = NdsExecutor::static_banks;
    check(accepted.empty() && g_runtime_cycles == 1003u && !g_nds_fast_limit, "a tick takes no IRQ");
    Recorder after;
    check(goes_on(ask(after).last) && after.log == "i", "attention takes it afterwards");
    calm(cpu);

    g_nds_irq_pending_cache[1 - cpu] = 1u;
    Recorder other;
    check(goes_on(ask(other).first) && other.log.empty(), "the other CPU's IRQ");
    calm(cpu);
}

// Pending but masked, and every way to unmask.
void masked() {
    const NdsCpu cpu = g_nds_active;
    const struct { const char* name; std::function<void()> unmask; } ways[] = {
        {"MSR", [] { runtime_msr_cpsr(kSys, 1u); }},
        {"exception return", [] { runtime_exception_return(kCode + 8u); }},
        {"CPSR restore", [] { runtime_restore_cpsr_from_spsr(); }},
    };
    for (const auto& way : ways) {
        const std::string name = way.name;
        for (bool pending : {true, false}) {
            runtime_msr_cpsr(CPSR_I_BIT | kSvc, 1u);
            runtime_msr_spsr(CPSR_I_BIT | kSys, 1u);
            g_nds_irq_pending_cache[cpu] = pending;
            Recorder r;
            check(goes_on(ask(r).first) && r.log.empty() && g_nds_fast_limit == kCap,
                  name + ": a masked IRQ does not hold the limit back");
            runtime_msr_cpsr(CPSR_I_BIT | kSvc, 1u);
            check(g_nds_fast_limit == kCap, name + ": still masked");
            runtime_msr_spsr(kSys, 1u);
            way.unmask();
            check(!(g_cpu.cpsr & CPSR_I_BIT) && g_nds_fast_limit == (pending ? 0u : kCap),
                  name + ": the limit goes when a pending IRQ is unmasked");
            check(fn_irq_due() == pending && goes_on(ask(r).last) &&
                  r.log == (pending ? "i" : ""), name + ": delivered at that boundary");
            calm(cpu);
        }
    }
}

// Row 6, and what a limit of 0 after it means.
void publish() {
    Recorder r;
    check(goes_on(ask(r).first) && r.log.empty() && g_nds_fast_limit == kCap, "nothing due");
    nds_reschedule_slice(g_nds_active == NDS_ARM9 ? 1500u >> NDS_ARM9_CLOCK_SHIFT : 1500u);
    check(!g_nds_fast_limit && goes_on(ask(r).first) && g_nds_fast_limit <= 1500u &&
          g_nds_fast_limit > g_runtime_cycles, "an earlier deadline is taken over");
    runtime_deferred_cycles_set(4u);
    check(!fn_publish_limit() && !g_nds_fast_limit, "HALT debt is charged first");
    runtime_deferred_cycles_set(0u);
    nds_set_cycle_cap(0u);
    check(!fn_publish_limit() && !g_nds_fast_limit, "no slice, no limit");
    calm(g_nds_active);
}

void throwing() {
    const NdsCpu cpu = g_nds_active;
    const auto boom = [] { throw std::runtime_error("inside"); };
    for (int kind = 0; kind < 3; ++kind) {
        Recorder r;
        r.on_service = [&] { boom(); return FnLeave::none; };
        r.on_code = [&](const NdsCodeNotices&) { boom(); return false; };
        r.on_irq = [&] { boom(); return FnLeave::none; };
        if (kind == 0) halted[cpu] = true;
        else if (kind == 1) write_bound_page();
        else g_nds_irq_pending_cache[cpu] = 1u;
        check(leaves(ask(r).last, FnLeave::exception) && fn_exception_stored() && r.log.size() == 1u,
              "an exception stays inside");
        bool caught = false;
        try { fn_rethrow_exception(); } catch (const std::runtime_error&) { caught = true; }
        check(caught, "until it is thrown again");
        calm(cpu);
    }
}
}  // namespace

int main() {
    bus_init();
    cp15_reset();
    runtime_init(nullptr);
    g_runtime_deep_trace = 0u;
    nds_mark_code_page(bus_page_cell(9, kBound), kNdsCodeBound);
    for (NdsCpu cpu : {NDS_ARM9, NDS_ARM7}) {
        context = cpu == NDS_ARM9 ? "ARM9" : "ARM7";
        calm(cpu);
        publish();
        debug_and_exception();
        sleep();
        code();
        slice_end();
        irq();
        masked();
        throwing();
    }
    if (failures) return 1;
    std::puts("function_attention_test: all checks passed");
    return 0;
}
