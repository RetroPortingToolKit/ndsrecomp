// function_provider_test.cpp -- the function-native ARM9 on the real scheduler,
// bus, page tables, CP15 and exception entry, with devices made for it.
//
// The guest program (function_program/ram.s) keeps going into devices, interrupts
// (nested too), SWIs, thread switches of both kinds, code that nobody knows, code
// that changes, deep recursion, halts and DMA, and writes the time and its registers
// to a device. The same run must come out in every way of running it.
#include "function_provider.h"

#include "execution_model.h"
#include "function_attention.h"
#include "function_program/words.h"
#include "guest_pages.h"
#include "io.h"
#include "profile_report.h"
#include "runtime_arm.h"
#include "scheduler.h"
#include "state.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" const FnBundle fnt32_bundle, fnt1_bundle;

namespace {
int failures = 0;
std::string context;
void check(bool ok, const std::string& what) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s: %s\n", context.c_str(), what.c_str());
}

// ── Devices ─────────────────────────────────────────────────────────────
constexpr uint32_t kIo = 0x04000100u;
struct Access {
    uint32_t address, value, pc, status;
    uint64_t cycles;
    bool operator==(const Access&) const = default;
};
struct Devices {
    std::vector<Access> log;            // every access, with the time and place
    uint32_t reg[64] = {};
    uint32_t irq = 0u;
    uint64_t irq_at = UINT64_MAX;       // system cycles
    bool halted = false, stalled = false, event_break = false, done = false;
    uint64_t halted_at = 0u, stalled_at = 0u, dma_left = 0u;
    uint64_t retired = 0u;
    std::function<void(uint32_t address, uint32_t value)> on_write;
    std::function<void()> on_read, on_event;
} dev;
void set_irq(uint32_t bits) {
    dev.irq = bits;
    g_nds_irq_pending_cache[0] = bits;
    if (bits) runtime_clear_fast_limit();
}
void log_access(uint32_t address, uint32_t value) {
    dev.log.push_back({address, value, g_cpu.R[15], g_cpu.cpsr & 0xFFu, g_runtime_cycles});
}
}  // namespace

uint32_t nds_io_read(uint32_t address, uint32_t width) {
    const uint32_t at = address - kIo;
    uint32_t value = at < 4u ? uint32_t(g_runtime_cycles) : at == 0xCu ? dev.irq : at < 256u ? dev.reg[at / 4u] : 0u;
    if (width < 4u) value = value >> 8u * (address & 3u) & (width == 1u ? 0xFFu : 0xFFFFu);
    log_access(address, value);
    if (dev.on_read) dev.on_read();
    return value;
}
void nds_io_write(uint32_t address, uint32_t value, uint32_t) {
    log_access(address | 1u << 31, value);
    const uint32_t at = address - kIo;
    if (at < 256u) dev.reg[at / 4u] = value;
    switch (at) {
        case 0x08: set_irq(dev.irq | value); break;
        case 0x0C: set_irq(dev.irq & ~value); break;
        case 0x10:
            dev.stalled = true;
            dev.stalled_at = g_runtime_cycles;
            dev.dma_left = value;
            runtime_clear_fast_limit();
            break;
        case 0x14: nds_cpu_enter_halt(0); break;
        case 0x18:
            dev.irq_at = (g_runtime_cycles >> NDS_ARM9_CLOCK_SHIFT) + 100u + value;
            nds_reschedule_slice(dev.irq_at);
            break;
        case 0x1C: dev.done = true; break;
    }
    if (dev.on_write) dev.on_write(at, value);
}
uint64_t nds_next_system_event_time() { return dev.irq_at; }
void nds_run_system_events(uint64_t now) {
    if (dev.on_event) dev.on_event();
    if (now < dev.irq_at) return;
    dev.irq_at = UINT64_MAX;
    set_irq(dev.irq | 1u);
}
void nds_cpu_enter_halt(int cpu) {
    check(cpu == 0, "the ARM9 halts");
    dev.halted = true;
    dev.halted_at = g_runtime_cycles;
    runtime_clear_fast_limit();
}
void nds_cpu_wake(int) { dev.halted = false; }
bool nds_halt_wake_pending(int cpu) { return cpu == 0 && dev.irq; }
unsigned long long nds_halt_entry_cycle(int) { return dev.halted_at; }
unsigned long long nds_dma_entry_cycle(int) { return dev.stalled_at; }
void nds_dma_run(int, unsigned long long cap) {
    const uint64_t n = std::min<uint64_t>(dev.dma_left, cap - g_runtime_cycles);
    g_runtime_cycles += n;
    dev.dma_left -= n;
    dev.stalled = dev.dma_left != 0u;
}
bool nds_cpu_halted(int cpu) { return cpu == 0 && dev.halted; }
bool nds_dma_cpu_stalled(int cpu) { return cpu == 0 && dev.stalled; }
bool nds_event_break_hit() { return dev.event_break; }
uint32_t nds_irq_pending(int cpu) { return g_nds_irq_pending_cache[cpu]; }
void nds_note_irq_accept(int, uint32_t pc) { log_access(0u, pc); }
extern "C" uint32_t g_insn_hook_armed = 0u;
uint64_t shared;
void nds_instruction_share_note_functions(int, uint64_t functions, uint64_t interpreted) { shared += functions + interpreted; }
void nds_note_insn_retired(int cpu) { ++dev.retired; ++g_insn_count[cpu]; }

namespace {
// ── Machine ─────────────────────────────────────────────────────────────
constexpr uint32_t kLoop7 = 0x02008000u, kFeatures = 0x02010080u;
constexpr FnBundle kNone{FN_ABI_VERSION, 5u, 32u, 0u, 0u, 0u, 0u, nullptr, nullptr, nullptr, nullptr};
uint64_t steps7;
bool arm7_writes, arm7_unwinds;

// The other CPU writes into bound code of the ARM9: the same bytes, others, and
// the first ones again.
void loop7() {
    ++steps7;
    runtime_tick(3u);
    if (arm7_writes && steps7 % 500u == 0u)
        bus_write_u32(k_leaf_b, 0xE3A02005u + (steps7 / 1500u % 3u == 1u ? 2u : 0u));    // mov r2, #5 or #7
    if (arm7_unwinds) g_nds_unwinding = 1u;
    g_cpu.R[15] = kLoop7;
}
const NdsDispatchEntry entry7[] = {{kLoop7, 0, loop7, nullptr}};

template <size_t N> void put(uint32_t at, const uint32_t (&words)[N]) {
    for (size_t k = 0; k < N; ++k) bus_write_u32(at + uint32_t(4u * k), words[k]);
}

void machine(const FnBundle& bundle, NdsFunctionOptions options, uint32_t pc, uint32_t features) {
    dev = Devices{};
    shared = 0u;
    steps7 = 0u;
    arm7_writes = features & 1u;
    arm7_unwinds = false;
    g_nds_irq_pending_cache[0] = g_nds_irq_pending_cache[1] = 0u;
    g_insn_count[0] = g_insn_count[1] = 0u;
    g_runtime_break_pc = 0u;
    g_insn_hook_armed = 0u;
    g_runtime_deep_trace = 0u;
    bus_init();
    cp15_reset();
    g_cpu = {};
    g_nds_active = NDS_ARM9;
    runtime_coproc_write(15u, 0u, 1u, 0u, 0u, 0x2078u);     // high vectors
    put(k_ram_base, k_ram);
    put(k_ram_page_base, k_ram_page);
    put(k_unknown_base, k_unknown);
    bus_load_arm9_bios(reinterpret_cast<const uint8_t*>(k_bios), sizeof(k_bios));
    bus_write_u32(kFeatures, features);
    // The thread that yields to the first one: nine registers, then where it is.
    bus_write_u32(0x02010000u, 0x0201E000u - 36u);
    bus_write_u32(0x0201E000u - 4u, k_thread_b);
    // The threads that an IRQ switches between.
    bus_write_u32(0x02010040u, 0x02010300u);
    bus_write_u32(0x02010044u, 0x02010400u);
    bus_write_u32(0x02010400u + 52u, 0x0201C000u);
    bus_write_u32(0x02010400u + 60u, 0x1Fu);
    bus_write_u32(0x02010400u + 64u, k_thread_c + 4u);
    runtime_deferred_cycles_set(0);
    runtime_call_stack_restore(nullptr, 0);
    scheduler_init();
    scheduler_set_cpu_boot(0, pc, 0x0201A000u, 0x02018000u, 0u);
    scheduler_reset_cpu(1, kLoop7, 0xDFu);
    nds_function_native_use(bundle, options);
}

// "name", or the first "name" behind "group".
uint64_t json_number(const std::string& name, const std::string& group = "executor") {
    const std::string json = nds_function_native_json(false), key = "\"" + name + "\":";
    const size_t at = json.find(key, json.find("\"" + group + "\":"));
    if (at == std::string::npos) { check(false, "the report has " + name); return 0u; }
    return std::strtoull(json.c_str() + at + key.size(), nullptr, 10);
}

struct Result {
    std::vector<Access> log;
    uint64_t cycles[2], instructions, rounds, system;
    uint64_t slices[4];         // where they ended: late, by how much, early, by how much
    NdsSchedulerProfile::RoundEnds run, waited;     // and why the rounds did
    std::vector<uint8_t> ram;
    ArmCpuState cpu;
};
Result finish(uint64_t limit = 400000u) {
    Result r{};
    NdsSchedulerProfile p{};
    scheduler_profile(&p);
    const auto ends = [&p] {
        uint64_t n = 0u;
        for (const auto* e : {&p.rounds_run, &p.rounds_waited}) n += e->limit + e->deadline + e->timer + e->shortened + e->stopped;
        return n;
    };
    const uint64_t before = ends();
    auto after = [&] { return ++r.rounds >= limit || dev.done; };
    check(scheduler_run_until(after) == SchedulerStop::until, "the CPU does not stop");
    check(dev.done, "the program comes to its end");
    check(scheduler_savestate_quiescent() && !g_nds_function_depth, "no frame is left");
    r.log = dev.log;
    r.cycles[0] = scheduler_cpu_cycles(0);
    r.cycles[1] = scheduler_cpu_cycles(1);
    r.instructions = g_insn_count[0];
    r.system = scheduler_system_timestamp();
    scheduler_profile(&p);
    const uint64_t slices[] = {p.arm9_slices_late, p.arm9_cycles_late, p.arm9_slices_early, p.arm9_cycles_early};
    std::copy(std::begin(slices), std::end(slices), r.slices);
    r.run = p.rounds_run;
    r.waited = p.rounds_waited;
    check(ends() - before == r.rounds, "every round ends for one reason");
    r.ram.resize(0x20000u);
    bus_debug_copy(9, 0x02000000u, r.ram.data(), 0x20000u);
    r.cpu = scheduler_cpu_state(0);
    check(nds_function_counters().instructions == r.instructions, "every instruction is counted once");
    check(nds_function_counters().interpreted <= r.instructions, "and those interpreted are among them");
    check(shared == r.instructions, "the exit report has them all");
    check(g_nds_stray_dispatches == 0u, "nothing goes through the dispatcher");
    check(g_nds_function_service.failed_asserts == 0u, "the CPU comes back from each round");
    return r;
}
void same_log(const Result& a, const Result& b) {
    const size_t n = std::min(a.log.size(), b.log.size());
    size_t k = 0u;
    while (k < n && a.log[k] == b.log[k]) ++k;
    if (k == a.log.size() && k == b.log.size()) return;
    check(false, "the same accesses");
    for (const Result* r : {&a, &b})
        for (size_t i = k > 3u ? k - 3u : 0u; i < std::min(r->log.size(), k + 3u); ++i)
            std::fprintf(stderr, "    %s %zu of %zu: %08X = %08X from %08X/%02X at %llu\n", r == &a ? "first" : "second",
                         i, r->log.size(), r->log[i].address, r->log[i].value, r->log[i].pc, r->log[i].status,
                         static_cast<unsigned long long>(r->log[i].cycles));
}
void same(const Result& a, const Result& b, bool clocks) {
    same_log(a, b);
    if (!clocks) return;
    check(a.cycles[0] == b.cycles[0] && a.cycles[1] == b.cycles[1] && a.system == b.system, "the same time");
    check(a.rounds == b.rounds, "in as many rounds");
    check(std::equal(std::begin(a.slices), std::end(a.slices), b.slices), "with slices that end at the same places");
    check(std::memcmp(&a.run, &b.run, sizeof(a.run)) == 0 && std::memcmp(&a.waited, &b.waited, sizeof(a.waited)) == 0,
          "for the same reasons");
    check(a.instructions == b.instructions, "of as many instructions");
    check(a.ram == b.ram, "the same memory");
    check(std::memcmp(&a.cpu, &b.cpu, sizeof(a.cpu)) == 0, "the same registers");
}

constexpr NdsFunctionOptions kUsual{true, false}, kLeaving{true, true}, kInterpreted{false, false},
    kInterpretedLeaving{false, true};

// ── The whole program ───────────────────────────────────────────────────
void whole() {
    for (const uint32_t features : {0u, 1u}) {
        const std::string how = features ? "with timed events" : "without";
        const auto run = [&](const char* name, const FnBundle& bundle, NdsFunctionOptions options) {
            context = std::string(name) + ", " + how;
            machine(bundle, options, k_start, features);
            return finish();
        };
        const Result reference = run("interpreter alone", kNone, kUsual);
        check(reference.log.size() > 5000u, "the program is worth running");
        const uint64_t services = nds_function_counters().services;
        check(services + 1u >= reference.rounds / 2u && nds_function_counters().by_cause[size_t(FnInterpreted::unknown)],
              "rounds end from inside");
        const Result left = run("interpreter, leaving every round", kNone, kLeaving);
        same(reference, left, true);
        check(nds_function_counters().services == 0u && json_number("limit_reached", "left") > services / 2u,
              "that one does leave");

        const Result every = run("bodies that stop everywhere", fnt1_bundle, kUsual);
        same(reference, every, true);
        check(nds_function_counters().interpreted * 4u < every.instructions, "bodies do run");

        const Result off = run("bodies switched off", fnt32_bundle, kInterpreted);
        same(reference, off, true);
        check(nds_function_counters().interpreted == off.instructions, "none runs");

        const Result bodies = run("bodies", fnt32_bundle, kUsual);
        // Where a slice ends depends on where a body can stop. Without events
        // that hang on it, that is no difference to the guest.
        if (!features) same(reference, bodies, false);
        const auto& c = nds_function_counters();
        check(c.interpreted * 4u < bodies.instructions, "bodies do run");
        check(c.nested_irq > 200u && c.nested_swi == 256u, "interrupts and SWIs");
        check(json_number("depth", "frames_dropped") >= 2u, "deep recursion drops the frames");
        check(json_number("thread_switch", "frames_dropped") > 10u, "so do threads");
        // victim becomes different 128 times; the first mapping of memory counts too.
        check(features ? c.changed > 129u : c.changed == 129u, "every change of code is seen");
        check(c.by_cause[size_t(FnInterpreted::changed)] > 0u && c.by_cause[size_t(FnInterpreted::unknown)] > 0u &&
              c.by_cause[size_t(FnInterpreted::step)] > 0u && c.by_cause[size_t(FnInterpreted::resume)] > 0u &&
              c.by_cause[size_t(FnInterpreted::inside)] > 0u, "and interpreted, like what nobody knows");
        check(json_number("irq", "nested_runners") == c.nested_irq && json_number("swi", "nested_runners") == 256u &&
              json_number("miss", "nested_runners") > 200u && json_number("code_changed", "frames_dropped") >= 129u,
              "nested runners and dropped frames");
        check(c.attention[size_t(FnCause::irq)] == c.nested_irq && c.attention[size_t(FnCause::slice)] &&
              c.attention[size_t(FnCause::code)], "causes of attention");
        check(bodies.run.limit > 100u && bodies.run.deadline > 100u, "rounds end at the limit and at deadlines");
        if (features) check(bodies.run.stopped > 10u && bodies.waited.limit > 5u, "and with the CPU stopped");
        std::printf("rounds with the ARM9: %llu limit, %llu deadline, %llu shortened, %llu stopped; without: %llu, %llu, %llu timer\n",
                    static_cast<unsigned long long>(bodies.run.limit), static_cast<unsigned long long>(bodies.run.deadline),
                    static_cast<unsigned long long>(bodies.run.shortened), static_cast<unsigned long long>(bodies.run.stopped),
                    static_cast<unsigned long long>(bodies.waited.limit), static_cast<unsigned long long>(bodies.waited.deadline),
                    static_cast<unsigned long long>(bodies.waited.timer));
        if (features) check(c.attention[size_t(FnCause::halt)] > 5u && c.attention[size_t(FnCause::dma)] > 5u, "halts and DMA");
        std::printf("%s: %llu instructions, %llu interpreted, %zu accesses, %llu rounds, stack %u bytes on %u levels\n",
                    how.c_str(), static_cast<unsigned long long>(bodies.instructions),
                    static_cast<unsigned long long>(c.interpreted), bodies.log.size(),
                    static_cast<unsigned long long>(bodies.rounds), c.stack_bytes, c.stack_levels);

        same(bodies, run("bodies, leaving every round", fnt32_bundle, kLeaving), true);

        // Somebody who wants to see each instruction gets the interpreter.
        context = "observed, " + how;
        machine(fnt32_bundle, kUsual, k_start, features);
        g_insn_hook_armed = 1u;
        const Result observed = finish();
        g_insn_hook_armed = 0u;
        same(reference, observed, true);
        check(dev.retired == observed.instructions && nds_function_counters().by_cause[size_t(FnInterpreted::observed)],
              "each one is shown");
    }
}

// A handler that keeps an interrupt waiting returns to another thread, which lets
// it in. The interpreter alone is no reference for that, because both run in the
// same runner: the CPU takes it before the first instruction of that thread.
void another_thread_lets_in() {
    constexpr uint32_t handler[] = {
        0xE594100Cu, 0xE584100Cu,               // ldr r1, [r4, #12]; str r1, [r4, #12]
        0xE3550000u, 0xE2855001u,               // cmp r5, #0; add r5, r5, #1
        0x1584001Cu, 0x1AFFFFFEu,               // the second time: strne r0, [r4, #28]; bne .
        0xE5846008u, 0xE51FE000u, 0xE25EF004u,  // str r6, [r4, #8]; ldr lr, =; subs pc, lr, #4
        0x0200C104u};
    constexpr uint32_t first[] = {0xE321F01Fu, 0xE3A04301u, 0xE2844C01u, 0xE3A06001u, 0xE5846008u, 0xEAFFFFFEu};
    constexpr uint32_t other[] = {0xE2800001u, 0xEAFFFFFDu};    // counts in r0 what it runs
    uint32_t bios[16] = {};
    std::copy(std::begin(handler), std::end(handler), bios + 6);    // at the vector
    for (const bool bound : {false, true})
        for (const NdsFunctionOptions& options : {kUsual, kLeaving}) {
            context = std::string("another thread lets an interrupt in, ") + (bound ? "bodies" : "interpreter") +
                      (options.leave_every_round ? ", leaving every round" : "");
            machine(bound ? fnt32_bundle : kNone, options, 0x0200C000u, 0u);
            put(0x0200C000u, first);
            put(0x0200C100u, other);
            bus_load_arm9_bios(reinterpret_cast<const uint8_t*>(bios), sizeof(bios));
            finish();
            std::vector<uint32_t> taken;
            for (const Access& a : dev.log) if (!a.address) taken.push_back(a.value);
            check(taken.size() == 2u && taken[1] == 0x0200C100u, "it is taken where that thread goes on");
            check(dev.reg[7] == 0u, "before any instruction of it");
            check(json_number("thread_switch", "frames_dropped") >= 1u, "with the frames of the first one dropped");
        }
}

// ── Two overlays at one place ──────────────────────────────────────────
// Which of them is there is known by its bytes alone. A body of the other one
// would give other numbers than the interpreter, which reads what is there.
void overlays() {
    for (const bool device : {false, true}) {       // who writes them: the CPU, or a device
        const auto run = [&](const char* name, const FnBundle& bundle, NdsFunctionOptions options) {
            context = std::string("overlays, ") + (device ? "written by a device, " : "") + name;
            machine(bundle, options, k_loader_base, 0u);
            put(k_loader_base, k_loader);
            put(0x02038000u, k_overlay_a);
            put(0x02039000u, k_overlay_b);
            dev.reg[13] = device;
            if (device) dev.on_write = [](uint32_t at, uint32_t which) {
                if (at != 0x30u) return;
                if (which) put(k_overlay_base, k_overlay_b); else put(k_overlay_base, k_overlay_a);
            };
            return finish();
        };
        const Result reference = run("interpreter alone", kNone, kUsual);
        same(reference, run("interpreter, leaving every round", kNone, kLeaving), true);
        same(reference, run("bodies that stop everywhere", fnt1_bundle, kUsual), true);
        const Result bodies = run("bodies", fnt32_bundle, kUsual);
        same(reference, bodies, false);
        const auto& c = nds_function_counters();
        // 48 times the frame that waits belongs to the overlay that goes.
        check(json_number("code_changed", "frames_dropped") >= 48u, "a waiting frame goes with its overlay");
        check(c.changed >= 48u, "every exchange is seen");
        check(!c.by_cause[size_t(FnInterpreted::unknown)] && !c.by_cause[size_t(FnInterpreted::changed)],
              "and the bodies of the other one are found");
        std::printf("overlays%s: %llu instructions, %llu interpreted, %llu functions different\n", device ? ", device" : "",
                    static_cast<unsigned long long>(bodies.instructions), static_cast<unsigned long long>(c.interpreted),
                    static_cast<unsigned long long>(json_number("functions_different")));
        same(bodies, run("bodies, leaving every round", fnt32_bundle, kLeaving), true);
    }
}

// ── One cause at a time ─────────────────────────────────────────────────
uint64_t left(FnLeave why) { return nds_function_counters().left[size_t(why)]; }
SchedulerStop run_rounds(uint64_t n) {
    uint64_t rounds = 0u;
    auto after = [&] { return ++rounds >= n; };
    return scheduler_run_until(after);
}

void stops() {
    context = "undefined instruction";
    machine(fnt32_bundle, kUsual, 0x0200C000u, 0u);
    bus_write_u32(0x0200C000u, 0xE1A00000u);
    bus_write_u32(0x0200C004u, 0xE7F000F0u);
    check(run_rounds(100u) == SchedulerStop::arm9_halted, "stops the CPU");
    check(std::string(scheduler_cpu_halt_reason(0)) == "function-native: undefined pc=0200C004 raw=E7F000F0 thumb=0",
          std::string("says where: ") + (scheduler_cpu_halt_reason(0) ? scheduler_cpu_halt_reason(0) : "nothing"));
    check(scheduler_cpu_state(0).R[15] == 0x0200C004u && left(FnLeave::cpu_halted) == 1u, "at that instruction");

    context = "jump to nowhere";
    machine(fnt32_bundle, kUsual, 0x0200C000u, 0u);
    bus_write_u32(0x0200C000u, 0xE3A0F301u);        // mov pc, #0x04000000
    check(run_rounds(100u) == SchedulerStop::arm9_halted && dev.log.empty(), "stops without asking a device");
    check(std::string(scheduler_cpu_halt_reason(0) ? scheduler_cpu_halt_reason(0) : "").find("no code at pc=04000000") !=
          std::string::npos, "says so");

    context = "event break";
    machine(fnt32_bundle, kUsual, k_start, 0u);
    dev.on_write = [](uint32_t at, uint32_t) {
        if (at != 4u || dev.log.size() <= 200u) return;
        dev.event_break = true;
        runtime_clear_fast_limit();
    };
    uint32_t stopped_at = 0u;
    auto after = [&] { stopped_at = scheduler_cpu_state(0).R[15]; return dev.event_break; };
    scheduler_run_until(after);
    const Access last = dev.log.back();
    check(left(FnLeave::debug_stop) == 1u && nds_function_counters().attention[size_t(FnCause::debug_stop)] == 1u, "leaves");
    check(stopped_at == last.pc + (last.status & CPSR_T_BIT ? 2u : 4u), "right behind the access");
    dev.on_write = nullptr;
    dev.event_break = false;
    check(finish().log.size() > 5000u, "and the program goes on");

    context = "break at an address";
    machine(fnt32_bundle, kUsual, k_start, 0u);
    g_runtime_break_pc = k_leaf_b;
    check(run_rounds(100000u) == SchedulerStop::arm9_halted && scheduler_cpu_state(0).R[15] == k_leaf_b, "stops there");
    g_runtime_break_pc = 0u;

    context = "exception of a device";
    for (const bool read : {false, true}) {
        machine(fnt32_bundle, kUsual, k_start, 0u);
        const auto fail = [] { if (dev.log.size() >= 300u) throw std::runtime_error("device"); };
        if (read) dev.on_read = fail; else dev.on_write = [fail](uint32_t, uint32_t) { fail(); };
        std::string caught;
        try { run_rounds(100000u); } catch (const std::exception& e) { caught = e.what(); }
        check(caught == "device", "comes out of the scheduler");
        check(!g_nds_function_depth && scheduler_savestate_quiescent(), "with every frame gone");
        dev.on_read = nullptr;
        dev.on_write = nullptr;
        check(finish().log.size() > 5000u, "and the next run goes on");
    }

    context = "exception between two rounds";
    machine(fnt32_bundle, kUsual, k_start, 0u);
    uint64_t events = 0u;
    dev.on_event = [&] { if (++events == 200u) throw std::runtime_error("event"); };
    std::string caught;
    try { run_rounds(100000u); } catch (const std::exception& e) { caught = e.what(); }
    check(caught == "event" && left(FnLeave::exception) == 1u &&
          nds_function_counters().attention[size_t(FnCause::exception)] == 1u, "comes out of the scheduler");
    check(!g_nds_function_depth && scheduler_savestate_quiescent(), "with every frame gone");
    check(finish().log.size() > 5000u, "and the next run goes on");

    context = "the ARM9 comes back different";
    machine(fnt32_bundle, kUsual, k_start, 0u);
    const uint64_t failed = g_nds_function_service.failed_asserts;
    int rounds = 0;
    auto change = [&] {
        if (++rounds == 5) const_cast<ArmCpuState&>(scheduler_cpu_state(0)).R[13] ^= 0x100u;
        return rounds > 100;
    };
    check(scheduler_run_until(change) == SchedulerStop::arm9_halted, "stops the CPU");
    check(g_nds_function_service.failed_asserts == failed + 1u && json_number("failed_service_asserts") == failed + 1u, "and is counted");
    g_nds_function_service.failed_asserts = 0u;

    context = "a deadline that comes nearer";
    machine(fnt32_bundle, kUsual, k_start, 0u);
    dev.on_write = [](uint32_t at, uint32_t) {
        if (at != 0x24u) return;
        dev.irq_at = (g_runtime_cycles >> NDS_ARM9_CLOCK_SHIFT) + 6u;
        nds_reschedule_slice(dev.irq_at);
    };
    check(finish().run.shortened > 100u, "ends its round");

    context = "unwind flag left by the other CPU";
    machine(fnt32_bundle, kUsual, k_start, 0u);
    const uint64_t cleared = g_nds_function_service.cleared_unwind;
    arm7_unwinds = true;
    finish();
    check(g_nds_function_service.cleared_unwind > cleared, "is cleared and counted");

    context = "stray dispatch";
    machine(fnt32_bundle, kUsual, k_start, 0u);
    g_nds_active = NDS_ARM9;
    static const NdsDispatchEntry nothing[] = {{0x0200D000u, 0, [] {}, nullptr}};
    nds_register_dispatch(NDS_ARM9, nothing, 1, 0xFFFF0000u);
    runtime_dispatch(0x0200D000u);
    check(json_number("stray_dispatches") == 1u, "is counted");
    g_nds_stray_dispatches = 0u;
}

// Host code that keeps the CPU busy without letting it run: two hooks that lead to
// each other, each after a DMA of no length. Rounds go by, and no time.
uint64_t turns;
uint32_t turn(uint32_t to) {
    ++turns;
    dev.stalled = true;
    dev.stalled_at = g_runtime_cycles;
    runtime_clear_fast_limit();
    return to;
}
void no_progress() {
    context = "no progress";
    machine(fnt32_bundle, kUsual, k_start, 0u);
    turns = 0u;
    nds_function_native_hook(k_leaf_a, [](uint32_t) { return turn(k_leaf_b); });
    nds_function_native_hook(k_leaf_b, [](uint32_t) { return turn(k_leaf_a); });
    check(run_rounds(UINT64_MAX) == SchedulerStop::arm9_halted, "stops the CPU");
    check(std::string(scheduler_cpu_halt_reason(0) ? scheduler_cpu_halt_reason(0) : "") == "function-native guard (no progress)",
          "says why");
    check(turns > 20'000'000u && turns < 20'001'000u, "after 20 million services at one time");
    check(left(FnLeave::cpu_halted) == 1u && !g_nds_function_depth, "and every frame is gone");
}

// ── Code ────────────────────────────────────────────────────────────────
uint32_t hooked;
void code() {
    context = "memory written from outside";
    machine(fnt32_bundle, kUsual, k_start, 0u);
    const auto rounds = [](uint64_t n) { run_rounds(n); };
    rounds(50u);
    // mov r2, #5 in leaf_b: two times round its loop instead, then as it was.
    const auto count = [](uint64_t n) {
        const size_t from = dev.log.size();
        run_rounds(n);
        size_t reads = 0u, calls = 0u;
        for (size_t k = from; k < dev.log.size(); ++k) {
            reads += dev.log[k].pc == k_leaf_b + 4u;
            calls += dev.log[k].pc == k_leaf_b + 4u && (k == from || dev.log[k - 1u].pc != k_leaf_b + 4u);
        }
        return std::pair(reads, calls);
    };
    count(1u);
    const uint64_t changed = nds_function_counters().changed;
    const uint64_t before = nds_function_counters().by_cause[size_t(FnInterpreted::changed)];
    bus_write_u8(k_leaf_b, 2u);
    const auto [reads, calls] = count(400u);
    check(calls > 2u && reads < calls * 3u, "the changed function runs");
    check(nds_function_counters().changed > changed, "it is seen");
    const uint64_t during = nds_function_counters().by_cause[size_t(FnInterpreted::changed)];
    check(during > before, "in the interpreter");
    bus_write_u8(k_leaf_b, 5u);
    count(100u);
    const uint64_t restored = nds_function_counters().by_cause[size_t(FnInterpreted::changed)];
    const auto [reads2, calls2] = count(400u);
    check(calls2 > 2u && reads2 > calls2 * 4u, "the restored function runs");
    // victim goes on changing: 3 instructions each time.
    const uint64_t after = nds_function_counters().by_cause[size_t(FnInterpreted::changed)] - restored;
    check(after < (during - before) / 2u, "in its body");

    context = "memory mapped away";
    machine(fnt32_bundle, kUsual, k_start, 0u);
    rounds(50u);
    const uint64_t remaps = nds_function_counters().attention[size_t(FnCause::code)];
    dev.on_write = [](uint32_t, uint32_t) { nds_code_remapped(); dev.on_write = nullptr; };
    check(finish().log.size() > 5000u, "the program goes on");
    check(nds_function_counters().attention[size_t(FnCause::code)] > remaps, "after everything is looked at again");

    context = "hook";
    machine(fnt32_bundle, kUsual, k_start, 0u);
    hooked = 0u;
    nds_function_native_hook(k_leaf_b, [](uint32_t pc) { ++hooked; return pc; });
    finish();
    check(hooked > 10u && nds_function_counters().hooks == hooked && json_number("functions_hooked") == 1u, "is called");
    const uint32_t calls_seen = hooked;
    machine(fnt32_bundle, kUsual, k_start, 0u);
    nds_function_native_hook(k_leaf_b, [](uint32_t) { ++hooked; return g_cpu.R[14]; });
    hooked = 0u;
    const Result skipped = finish();
    check(hooked == calls_seen, "and may stand for the function");
    // One that touches a device, and lets interrupts in at once.
    const auto touches = [&](NdsFunctionOptions options) {
        machine(fnt32_bundle, options, k_start, 0u);
        nds_function_native_hook(k_leaf_b, [](uint32_t pc) { ++hooked; bus_write_u32(kIo + 8u, 1u); return pc; });
        hooked = 0u;
        return finish();
    };
    const Result stays = touches(kUsual);
    const uint32_t stayed = hooked;
    same(stays, touches(kLeaving), true);
    check(stayed > 10u && hooked == stayed, "as often when all frames go after it");
    check(std::none_of(skipped.log.begin(), skipped.log.end(), [](const Access& a) { return a.pc == k_leaf_b + 4u; }),
          "which does not run then");

    // Host code for a function that waits in the middle of its work: it comes back
    // at an address in no function, twice at the same one, across rounds.
    context = "native service";
    static uint32_t begun, waited, ended;
    const auto served = [&](NdsFunctionOptions options) {
        machine(fnt32_bundle, options, k_start, 0u);
        begun = waited = ended = 0u;
        constexpr uint32_t kResume = 0x02380000u;
        nds_function_native_place(k_leaf_b, [](uint32_t) {
            ++begun;
            g_cpu.R[12] = 0u;       // of this thread, like all that a service keeps
            g_cpu.R[15] = kResume;
            runtime_tick(20u);
            return true;
        });
        nds_function_native_place(kResume, [](uint32_t) {
            ++waited;
            if (++g_cpu.R[12] < 3u) { runtime_tick(300u); return true; }
            ++ended;
            g_cpu.R[15] = g_cpu.R[14] & ~3u;
            runtime_tick(10u);
            return true;
        });
        return finish();
    };
    const Result waits = served(kUsual);
    const uint32_t calls_begun = begun;
    check(begun > 10u && ended + 1u >= begun && waited >= 3u * ended, "is called at its start and where it waits");
    check(nds_function_counters().native_services == begun + waited, "is counted");
    check(std::none_of(waits.log.begin(), waits.log.end(), [](const Access& a) { return a.pc == k_leaf_b + 4u; }),
          "the guest's code does not run");
    same(waits, served(kLeaving), true);
    check(begun == calls_begun, "as often when all frames go");
    machine(fnt32_bundle, kUsual, k_start, 0u);
    nds_function_native_place(k_leaf_b, [](uint32_t) { return false; });
    hooked = 0u;
    nds_function_native_hook(k_leaf_b, [](uint32_t pc) { ++hooked; return pc; });
    finish();
    check(hooked == calls_seen && nds_function_counters().native_services == 0u, "one that declines changes nothing");
}
}  // namespace

int main() {
    bus_init();
    cp15_reset();
    runtime_init(nullptr);
    nds_register_dispatch(NDS_ARM7, entry7, 1, 0u);
    g_nds_cpu_executor[0] = NdsExecutor::function_native;
    nds_function_native_install();
    whole();
    another_thread_lets_in();
    overlays();
    stops();
    no_progress();
    code();
    if (failures) return 1;
    std::puts("function_provider_test: all checks passed");
    return 0;
}
