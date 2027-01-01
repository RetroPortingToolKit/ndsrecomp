#include "function_provider.h"

#include "execution_model.h"
#include "function_attention.h"
#include "function_cost.h"
#include "guest_pages.h"
#include "io.h"
#include "native_service_entries.h"
#include "profile_report.h"
#include "runtime_arm.h"
#include "scheduler.h"
#include "state.h"

#include "function/runner.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

#if defined(NDS_FUNCTION_NATIVE)
extern "C" const FnBundle nds_function_bundle;
#endif

namespace {
using arm_function::FunctionHost;
using arm_function::Runner;

constexpr FnBundle kNoFunctions{FN_ABI_VERSION, 5u, 32u, 0u, 0u, 0u, 0u,
                                nullptr, nullptr, nullptr, nullptr};
// Calls that may nest on the host stack; with one more the frames are dropped. A
// level has taken up to 1.6 KB (level_bytes in the report), so all of them are
// about 400 KB of the 2 MB that a Windows program has. One DS title needs 28.
constexpr int kDepth = 256;
constexpr uint64_t kNoProgress = 20'000'000u;     // like the slice guard of the scheduler

constexpr const char* kCauseNames[] = {"exception", "debug_stop", "halt", "dma", "slice", "irq", "code"};
constexpr const char* kLeaveNames[] = {"none", "thread_switch", "code_changed", "depth",
                                       "limit_reached", "cpu_halted", "debug_stop", "exception"};
constexpr const char* kExitNames[] = {"limit_reached", "cpu_halted", "debug_stop", "exception"};
constexpr const char* kInterpretedNames[] = {"step", "resume", "unknown", "inside", "changed", "observed"};

// What the interpreter's instructions cost, added up as the runner asks for them.
struct MeteredCost final : NdsFunctionCost {
    mutable uint64_t paid = 0u;
    uint32_t cycles(const armv4t::Instr& ins, bool executed) const override {
        const uint32_t cost = NdsFunctionCost::cycles(ins, executed);
        paid += cost;
        return cost;
    }
};

struct Event {
    enum Kind : uint8_t { leave, missing, code } kind;
    uint8_t cause;
    uint32_t pc, caller;
    uint64_t cycles;
};

class Provider final : FunctionHost, FnRunner {
public:
    Provider(const FnBundle& bundle, const NdsFunctionOptions& options)
        : options_(options),
          runner_(arm_function::Arch::V5TE, g_cpu, nds_page_table(NDS_ARM9), *this, bundle, cost_, kDepth) {}

    void run() {
        struct Depth {
            Depth() { ++g_nds_function_depth; }
            ~Depth() { --g_nds_function_depth; }
        } depth;
        const char here = 0;
        base_ = &here;
        // Returns are in the guest's own registers and memory here.
        runtime_call_stack_restore(nullptr, 0);
        observed_ = g_insn_hook_armed || g_runtime_deep_trace || g_runtime_break_pc;
        runner_.native = options_.bodies && !observed_;
        limit_ = g_runtime_cycles;
        runner_.context.fuel = 0;       // so that service comes first
        runner_.context.attention = 0u;
        started_ = true;
        const Shares shares(*this);
        runner_.run();
        fn_rethrow_exception();
    }

    NdsFunctionCounters counters;
    const NdsFunctionOptions options_;
    bool started_ = false;
    std::map<uint32_t, NdsFunctionHook> hooks_;
    std::map<uint32_t, NdsFunctionPlace> places_;

    void hook(uint32_t pc, NdsFunctionHook call) {
        if (call) hooks_[pc] = call; else hooks_.erase(pc);
        runner_.hook(pc, call != nullptr);
    }
    void place(uint32_t pc, NdsFunctionPlace run) {
        if (run) places_[pc] = run; else places_.erase(pc);
        runner_.place(pc, run != nullptr);
    }
    std::string json(bool events) const;
    const NdsFunctionCounters& read() {
        counters.interpreted = cost_.paid / kNdsFunctionCycles + counters.by_cause[size_t(FnInterpreted::step)];
        return counters;
    }

    // Instructions of this slice for the exit report.
    void share() {
        read();
        nds_instruction_share_note_functions(NDS_ARM9, counters.instructions - counters.interpreted - shared_,
                                             counters.interpreted - shared_interpreted_);
        shared_ = counters.instructions - counters.interpreted;
        shared_interpreted_ = counters.interpreted;
    }

private:
    struct Shares {
        Provider& p;
        explicit Shares(Provider& p) : p(p) {}
        ~Shares() { p.share(); }
    };

    // ── The clock ───────────────────────────────────────────────────────
    // Bodies count fuel down; limit_ is the time at which it is used up.
    void time(int32_t left) {
        const uint64_t now = limit_ - uint64_t(int64_t(left));
        const int64_t instructions = int64_t(now - g_runtime_cycles) / int64_t(kNdsFunctionCycles);
        counters.instructions += uint64_t(instructions);
        // Observed instructions are counted one by one, before they run.
        if (!observed_) g_insn_count[NDS_ARM9] += uint64_t(instructions);
        g_runtime_cycles = now;
    }
    void refuel() {
        // With a limit of 0 everything asks again, but not without progress.
        limit_ = g_nds_fast_limit ? g_nds_fast_limit : g_runtime_cycles + 1u;
        later();
    }
    // The clock went on without the runner, by the entry of an exception.
    void later() { runner_.set_remaining(int32_t(int64_t(limit_ - g_runtime_cycles))); }
    // Asked after every instruction while there is an address to stop at.
    void ask() { if (!g_nds_fast_limit || g_runtime_break_pc) runner_.context.attention = 1u; }
    void break_at(uint32_t pc) {
        if (g_runtime_break_pc && (pc & ~1u) == (g_runtime_break_pc & ~1u)) nds_halt("break pc");
    }
    // An access of the instruction at context.site: devices see the time before
    // the instruction, and its address. Site 0 is a fetch or a comparison.
    struct Access {
        Provider& p;
        explicit Access(Provider& p) : p(p) {
            const uint32_t pc = FN_SITE_PC(p.runner_.context.site);
            p.time(p.runner_.remaining() + int32_t(kNdsFunctionCycles));
            g_cpu.R[15] = pc & ~1u;
            g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_T_BIT) | (pc & 1u ? CPSR_T_BIT : 0u);
        }
        ~Access() {
            p.time(p.runner_.remaining());
            p.ask();
        }
    };
    template <class T, class Bus> T load(uint32_t a, Bus bus) {
        if (!runner_.context.site) {
            if (runner_.checking()) {
                T value;
                bus_debug_copy(9, a, reinterpret_cast<uint8_t*>(&value), sizeof(T));
                return value;
            }
            // The interpreter's own undefined instruction.
            if (nowhere_) return T(sizeof(T) == 2 ? 0xDE00u : 0xE7F000F0u);
            return bus(a);
        }
        const Access access(*this);
        return bus(a);
    }
    uint8_t read8(uint32_t a) override { return load<uint8_t>(a, [](uint32_t at) { return bus_read_u8(at); }); }
    uint16_t read16(uint32_t a) override { return load<uint16_t>(a, [](uint32_t at) { return bus_read_u16(at); }); }
    uint32_t read32(uint32_t a) override { return load<uint32_t>(a, [](uint32_t at) { return bus_read_u32(at); }); }
    // Count transfers through the host, including interpreted and device
    // writes. A multiple-register store contributes one per register.
    uint64_t stores8_ = 0, stores16_ = 0, stores32_ = 0;
    void write8(uint32_t a, uint8_t v) override { const Access access(*this); ++stores8_; bus_write_u8(a, v); }
    void write16(uint32_t a, uint16_t v) override { const Access access(*this); ++stores16_; bus_write_u16(a, v); }
    void write32(uint32_t a, uint32_t v) override { const Access access(*this); ++stores32_; bus_write_u32(a, v); }
    void coproc_write(uint32_t cp, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t v) override {
        const Access access(*this);
        runtime_coproc_write(cp, op1, crn, crm, op2, v);
    }
    uint32_t coproc_read(uint32_t cp, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2) override {
        const Access access(*this);
        return runtime_coproc_read(cp, op1, crn, crm, op2);
    }
    void coproc_cdp(uint32_t cp, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2) override {
        const Access access(*this);
        runtime_coproc_cdp(cp, op1, crn, crm, op2);
    }

    // ── What the runner asks ────────────────────────────────────────────
    bool due() override {
        time(runner_.remaining());
        break_at(FN_SITE_PC(runner_.context.site));
        const FnAttention answer = fn_attention(*this, false);
        if (answer.action == FnAttention::go_on) { refuel(); return false; }
        return true;
    }
    uint32_t service(uint32_t pc) override {
        time(runner_.remaining());
        stack();
        break_at(pc);
        if (g_runtime_cycles != last_time_) { last_time_ = g_runtime_cycles; stuck_ = 0u; }
        else if (++stuck_ > kNoProgress) nds_halt("function-native guard (no progress)");
        gone_ = false;
        const FnAttention answer = fn_attention(*this, true);
        if (answer.action == FnAttention::go_on) { refuel(); return g_cpu.R[15]; }
        // Another handler's frames went, for a reason the runner knows.
        if (gone_) return FN_LEAVE;
        left(answer.reason, pc);
        // The runner has seen the change itself. Rounds may have passed before.
        if (answer.reason == FnLeave::code_changed) { refuel(); return pc; }
        if (answer.reason == FnLeave::exception) ++cause(FnCause::exception);    // run throws it again
        if (answer.reason == FnLeave::debug_stop) ++cause(FnCause::debug_stop);
        runner_.leave();
        // In or after the end of a round this may be the ARM7. Nothing of it changes,
        // because the runner puts back what it was given.
        return g_cpu.R[15];
    }
    uint32_t trap(Trap kind, uint32_t pc, uint32_t next) override {
        time(runner_.remaining());
        stack();
        if (kind == Trap::Undefined) {
            uint32_t raw = 0u;
            if (!nowhere_) bus_debug_copy(9, pc & ~1u, reinterpret_cast<uint8_t*>(&raw), pc & 1u ? 2u : 4u);
            std::snprintf(reason_, sizeof(reason_), "function-native: %s pc=%08X raw=%08X thumb=%u",
                          nowhere_ ? "no code at" : "undefined", pc & ~1u, raw, pc & 1u);
            nds_halt(reason_);
            ask();
            return pc & ~1u;    // which stops before it does anything there
        }
        ++counters.nested_swi;
        g_cpu.R[15] = next & ~1u;
        runtime_swi_enter(0u);
        later();
        ask();
        return g_cpu.R[15];
    }
    void code_page(uint32_t page) override {
        const uint32_t* cell = bus_page_cell(9, page << 12);
        if (!cell) return;
        Bound& bound = bound_[cell];
        if (std::find(bound.pages.begin(), bound.pages.end(), page) == bound.pages.end()) bound.pages.push_back(page);
        nds_mark_code_page(cell, kNdsCodeBound);
    }
    uint32_t hook(uint32_t pc) override {
        ++counters.hooks;
        const auto found = hooks_.find(pc);
        if (found == hooks_.end()) return pc;
        time(runner_.context.fuel);
        const uint32_t next = found->second(pc);
        ask();
        return next;
    }
    bool stand_in(uint32_t pc, uint32_t& next) override {
        const auto found = places_.find(pc);
        if (found == places_.end()) return false;
        time(runner_.context.fuel);
        const bool done = found->second(pc);
        if (done) {
            ++counters.native_services;
            next = g_cpu.R[15] | (g_cpu.cpsr & CPSR_T_BIT ? 1u : 0u);
            // A device access inside the service can shorten the slice, then
            // publish a nonzero deadline again. Our old fuel no longer owns
            // the clock. Settle at the returned PC before retrying a polling
            // service or resuming its caller, even if the old fuel is positive.
            runner_.context.attention = 1u;
        }
        later();
        if (!done) ask();
        return done;
    }
    void missing(uint32_t pc, Missing why) override {
        stretch_ = observed_ || !options_.bodies ? FnInterpreted::observed
            : why == Missing::Changed ? FnInterpreted::changed
            : why == Missing::Inside ? FnInterpreted::inside : FnInterpreted::unknown;
        stack();
        const uint64_t key = uint64_t(pc) << 32 | g_cpu.R[14];
        if (misses_.size() < 65536u || misses_.count(key)) {
            Miss& miss = misses_[key];
            ++miss.count;
            miss.why = stretch_;
        }
        note(Event::missing, uint8_t(stretch_), pc, g_cpu.R[14]);
    }
    void interpreting(uint32_t pc, bool asked) override {
        time(runner_.context.fuel);
        FnInterpreted why = stretch_;
        if (asked) why = FnInterpreted::step;
        else if (runner_.counters.resumed != resumed_) why = FnInterpreted::resume;
        resumed_ = runner_.counters.resumed;
        ++counters.by_cause[size_t(why)];
        if (observed_) {
            // The first half of a Thumb BL costs nothing and does not count.
            uint8_t raw[2] = {};
            if (pc & 1u) bus_debug_copy(9, pc & ~1u, raw, 2u);
            if (raw[1] >> 3 != 0x1Eu) nds_note_insn_retired(NDS_ARM9);
        }
        coverage_note_exec(0, pc & ~1u);
        nowhere_ = !bus_range_is_executable(pc & ~1u, pc & 1u ? 2u : 4u);
        ask();
    }

    // ── What attention asks ─────────────────────────────────────────────
    FnLeave service() override {
        ++cause(nds_cpu_halted(NDS_ARM9) ? FnCause::halt
                : nds_dma_cpu_stalled(NDS_ARM9) ? FnCause::dma : FnCause::slice);
        share();
        if (options_.leave_every_round) return FnLeave::limit_reached;
        ++counters.services;
        return scheduler_service_arm9();
    }
    bool code_changed(const NdsCodeNotices& notices) override {
        ++cause(FnCause::code);
        if (notices.remapped || notices.replaced) {
            if (!notices.replaced)
                for (auto& [cell, bound] : bound_) nds_mark_code_page(cell, 0u);
            bound_.clear();
            ++counters.changed;
            note(Event::code, 1u, 0u, 0u);
            runner_.wrote_all();
            return true;
        }
        bool any = false;
        for (const NdsCodeNotices::Page& page : notices.written) {
            const auto found = bound_.find(page.cell);
            if (found == bound_.end()) continue;
            Bound& bound = found->second;
            ++bound.notices;
            const uint64_t before = runner_.counters.different;
            for (const uint32_t at : bound.pages) runner_.wrote(at << 12, 4096u);
            const uint64_t differ = runner_.counters.different - before;
            const bool runs = std::any_of(bound.pages.begin(), bound.pages.end(),
                                          [&](uint32_t at) { return runner_.runs(at); });
            if (!differ && runs) continue;
            // Somebody writes here, so its functions are looked at again when they
            // are called, not at each store.
            for (const uint32_t at : bound.pages) runner_.release(at);
            nds_mark_code_page(page.cell, 0u);
            if (!differ) continue;
            any = true;
            counters.changed += differ;
            note(Event::code, 0u, bound.pages.front() << 12, uint32_t(differ));
        }
        return any;
    }
    FnLeave run_irq(const FnStop& stop) override {
        ++cause(FnCause::irq);
        ++counters.nested_irq;
        fn_publish_limit();
        const uint64_t site = runner_.context.site;
        refuel();
        const uint32_t next = [&] {
            const Nested nested(*this);
            return runner_.call(g_cpu.R[15], arm_function::Stop{stop.pc, stop.sp, stop.mode});
        }();
        runner_.context.site = site;
        if (next == FN_LEAVE) { gone_ = true; return FnLeave::thread_switch; }
        time(runner_.remaining());
        return FnLeave::none;
    }

    uint64_t& cause(FnCause c) { return counters.attention[size_t(c)]; }
    void left(FnLeave why, uint32_t pc) {
        ++counters.left[size_t(why)];
        if (why != FnLeave::limit_reached || !options_.leave_every_round) note(Event::leave, uint8_t(why), pc, g_cpu.R[14]);
    }
    void note(Event::Kind kind, uint8_t why, uint32_t pc, uint32_t caller) {
        events_[event_count_++ % std::size(events_)] = {kind, why, pc, caller, g_runtime_cycles};
    }
    // Every level is measured against the outermost place that a deeper one was
    // called from, so what the engine has below itself is in it too.
    void stack() {
        const char here = 0;
        const int level = kDepth - runner_.context.depth;
        const uint32_t used = uint32_t(base_ - &here);
        if (level > nested_level_)
            counters.level_bytes = std::max(counters.level_bytes, (used - nested_bytes_ + uint32_t(level - nested_level_) - 1u) /
                                                                      uint32_t(level - nested_level_));
        if (used <= counters.stack_bytes) return;
        counters.stack_bytes = used;
        counters.stack_levels = uint32_t(level);
    }
    // While an IRQ or a SWI runs from here.
    struct Nested {
        Provider& p;
        const uint32_t bytes = p.nested_bytes_;
        const int level = p.nested_level_;
        explicit Nested(Provider& p) : p(p) {
            const char here = 0;
            p.nested_bytes_ = uint32_t(p.base_ - &here);
            p.nested_level_ = kDepth - p.runner_.context.depth;
        }
        ~Nested() { p.nested_bytes_ = bytes; p.nested_level_ = level; }
    };

    struct Bound {
        std::vector<uint32_t> pages;    // where the CPU sees it
        uint64_t notices = 0u;
    };
    struct Miss {
        uint64_t count = 0u;
        FnInterpreted why = FnInterpreted::unknown;
    };
    MeteredCost cost_;
    Runner runner_;
    uint64_t limit_ = 0u, last_time_ = ~uint64_t{0}, stuck_ = 0u, resumed_ = 0u;
    uint64_t shared_ = 0u, shared_interpreted_ = 0u;
    bool observed_ = false, nowhere_ = false, gone_ = false;
    FnInterpreted stretch_ = FnInterpreted::unknown;
    const char* base_ = nullptr;
    uint32_t nested_bytes_ = 0u;
    int nested_level_ = 0;
    char reason_[128] = {};
    std::unordered_map<const uint32_t*, Bound> bound_;     // by page cell
    std::unordered_map<uint64_t, Miss> misses_;            // by address and LR
    Event events_[1024] = {};
    uint64_t event_count_ = 0u;
};

std::string text(uint64_t value) { return std::to_string(value); }
std::string address(uint32_t value) {
    char hex[16];
    std::snprintf(hex, sizeof(hex), "\"%08X\"", value);
    return hex;
}
template <size_t N> void named(std::string& out, const char* group, const char* const (&names)[N],
                               const uint64_t* values) {
    out += std::string(",\"") + group + "\":{";
    for (size_t k = 0; k < N; ++k)
        out += (k ? ",\"" : "\"") + std::string(names[k]) + "\":" + text(values[k]);
    out += "}";
}

std::string Provider::json(bool events) const {
    const auto& c = counters;
    const auto& r = runner_.counters;
    std::string out = "{\"executor\":\"function-native\",\"timing\":\"" + std::string(kNdsFunctionTiming) +
        "\",\"bodies\":" + (options_.bodies ? "true" : "false") +
        ",\"leave_every_round\":" + (options_.leave_every_round ? "true" : "false");
    const auto number = [&](const char* name, uint64_t value) { out += std::string(",\"") + name + "\":" + text(value); };
    number("services", c.services);
    number("inline_store_pages", nds_inline_store_pages(NDS_ARM9));
    number("callback_store_transfers", stores8_ + stores16_ + stores32_);
    number("callback_store_bytes", stores8_ + 2u * stores16_ + 4u * stores32_);
    named(out, "attention", kCauseNames, c.attention);
    named(out, "left", kExitNames, c.left + size_t(FnLeave::limit_reached));
    const char* const core_leaves[] = {"code_changed", "thread_switch", "depth", "asked"};
    const uint64_t core_left[] = {r.left_changed, r.left_switched, r.left_deep, r.left_asked};
    named(out, "frames_dropped", core_leaves, core_left);
    const char* const nested_names[] = {"irq", "swi", "miss"};
    const uint64_t nested[] = {c.nested_irq, c.nested_swi, r.nested - c.nested_irq - c.nested_swi};
    named(out, "nested_runners", nested_names, nested);
    const char* const entry_names[] = {"start", "back", "loop", "poll", "resume"};
    named(out, "entered_by_table", entry_names, r.entered);
    number("instructions", c.instructions);
    number("interpreted", c.interpreted);
    named(out, "interpreted_by_cause", kInterpretedNames, c.by_cause);
    number("polls", r.polls);
    number("attends", r.attends);
    number("runner_services", r.services);
    number("calls_by_address", r.calls);
    number("jumps_by_address", r.jumps);
    number("functions_checked", r.checked);
    number("functions_different", r.different);
    number("functions_changed", c.changed);
    number("functions_hooked", hooks_.size());
    number("hook_calls", c.hooks);
    number("native_service_places", places_.size());
    number("native_service_calls", c.native_services);
    number("failed_service_asserts", g_nds_function_service.failed_asserts);
    number("cleared_unwind", g_nds_function_service.cleared_unwind);
    number("stack_bytes", c.stack_bytes);
    number("stack_levels", c.stack_levels);
    number("level_bytes", c.level_bytes);
    number("depth_limit", kDepth);
    number("stray_dispatches", g_nds_stray_dispatches);

    out += ",\"steps_by_opcode\":{";
    bool comma = false;
    for (size_t op = 0; op < r.steps.size(); ++op) {
        if (!r.steps[op]) continue;
        out += (comma ? ",\"" : "\"") + text(op) + "\":" + text(r.steps[op]);
        comma = true;
    }
    out += "}";

    // The most frequent ones first; all of them when the events are asked for.
    const auto listed = [&](const char* name, auto& rows, auto count_of, auto print) {
        std::sort(rows.begin(), rows.end(), [&](const auto& a, const auto& b) {
            return count_of(a) != count_of(b) ? count_of(a) > count_of(b) : print(a) < print(b);
        });
        number((std::string(name) + "_total").c_str(), rows.size());
        out += std::string(",\"") + name + "\":[";
        for (size_t k = 0; k < rows.size() && (events || k < 24u); ++k)
            out += (k ? ",[" : "[") + print(rows[k]) + "," + text(count_of(rows[k])) + "]";
        out += "]";
    };
    std::vector<std::pair<uint64_t, Miss>> misses(misses_.begin(), misses_.end());
    listed("misses", misses, [](const auto& m) { return m.second.count; }, [](const auto& m) {
        return address(uint32_t(m.first >> 32)) + "," + address(uint32_t(m.first)) + ",\"" +
            kInterpretedNames[size_t(m.second.why)] + "\"";
    });
    std::vector<std::pair<uint32_t, uint64_t>> resumes(r.resumes.begin(), r.resumes.end());
    listed("resumes", resumes, [](const auto& m) { return m.second; }, [](const auto& m) { return address(m.first); });
    std::vector<std::pair<uint32_t, uint64_t>> pages;
    for (const auto& [cell, bound] : bound_)
        if (bound.notices) pages.push_back({bound.pages.front() << 12, bound.notices});
    listed("written_code_pages", pages, [](const auto& m) { return m.second; }, [](const auto& m) { return address(m.first); });
    number("bound_pages", bound_.size());
    number("events_total", event_count_);
    if (events) {
        out += ",\"events\":[";
        const uint64_t first = event_count_ > std::size(events_) ? event_count_ - std::size(events_) : 0u;
        for (uint64_t k = first; k < event_count_; ++k) {
            const Event& e = events_[k % std::size(events_)];
            const char* kind = e.kind == Event::leave ? "leave" : e.kind == Event::missing ? "missing" : "code";
            const char* why = e.kind == Event::leave ? kLeaveNames[e.cause]
                : e.kind == Event::missing ? kInterpretedNames[e.cause] : e.cause ? "remapped" : "written";
            out += std::string(k == first ? "[\"" : ",[\"") + kind + "\",\"" + why + "\"," + address(e.pc) + "," +
                address(e.caller) + "," + text(e.cycles) + "]";
        }
        out += "]";
    }
    return out + "}";
}

NdsFunctionOptions from_environment() {
    const auto is = [](const char* name, const char* value) {
        const char* set = std::getenv(name);
        return set && std::strcmp(set, value) == 0;
    };
    NdsFunctionOptions options;
    options.bodies = !is("NDS_FUNCTION_NATIVE_BODIES", "0");
    options.leave_every_round = is("NDS_FUNCTION_NATIVE_LEAVE", "round");
    return options;
}

Provider* g_provider = nullptr;     // never destroyed: the exit report reads it
Provider& provider() {
    if (!g_provider) {
#if defined(NDS_FUNCTION_NATIVE)
        g_provider = new Provider(nds_function_bundle, nds_function_options());
#else
        g_provider = new Provider(kNoFunctions, nds_function_options());
#endif
    }
    return *g_provider;
}
}  // namespace

bool nds_function_native_built() {
#if defined(NDS_FUNCTION_NATIVE)
    return true;
#else
    return false;
#endif
}
const NdsFunctionOptions& nds_function_options() {
    static const NdsFunctionOptions options = from_environment();
    return options;
}
void nds_function_native_install() {
    nds_native_service_entries(NDS_ARM9, [](uint32_t at) {
        provider().place(at, [](uint32_t pc) { return runtime_run_native_service(pc & ~1u, pc & 1u); });
    });
    scheduler_use_function_provider([] { provider().run(); });
}
const NdsFunctionCounters& nds_function_counters() { return provider().read(); }
std::string nds_function_native_json(bool events) {
    if (!g_provider) return "{\"executor\":\"none\"}";
    g_provider->read();
    return g_provider->json(events);
}
void nds_function_native_report() {
    if (g_provider && g_provider->started_)
        std::fprintf(stderr, "[function-native] %s\n", nds_function_native_json(false).c_str());
}
void nds_function_native_hook(uint32_t pc, NdsFunctionHook hook) { provider().hook(pc, hook); }
void nds_function_native_place(uint32_t pc, NdsFunctionPlace run) { provider().place(pc, run); }
void nds_function_native_use(const FnBundle& bundle, const NdsFunctionOptions& options) {
    delete g_provider;
    g_provider = new Provider(bundle, options);
}
