// function_provider.h -- runs the ARM9 on generated guest functions.
//
// The core's arm_function::Runner calls the functions and interprets what has
// none; this is its host. It keeps the guest clock, takes interrupts and changes
// of code from fn_attention, and stays on the host stack from one round to the
// next (scheduler_service_arm9): docs/function-native.md, "From round to round".
#pragma once

#include "function/function_abi.h"

#include <cstdint>
#include <string>

// Whether this build has generated functions (NDS_FUNCTION_NATIVE).
bool nds_function_native_built();
// Tell the scheduler of this provider. Once, before the ARM9 runs on it and after
// the native services of the title are known: they stand for guest code here too.
void nds_function_native_install();

// Development settings, from the environment and fixed before the first run.
struct NdsFunctionOptions {
    // NDS_FUNCTION_NATIVE_BODIES=0: the interpreter runs everything.
    bool bodies = true;
    // NDS_FUNCTION_NATIVE_LEAVE=round: drop all host frames at the end of each
    // slice. The guest must not be able to tell.
    bool leave_every_round = false;
};
const NdsFunctionOptions& nds_function_options();

// ── Counters ────────────────────────────────────────────────────────────
// Always on, from the start of the process. Bumped where bodies do not run.
enum class FnCause : uint8_t { exception, debug_stop, halt, dma, slice, irq, code, count };
enum class FnInterpreted : uint8_t {
    step,           // one instruction that a body leaves to the interpreter
    resume,         // from a place where a body stopped to its next entry
    unknown,        // no function has the address
    inside,         // one has, but no entry there
    changed,        // the bytes are not those the function was made from
    observed,       // somebody wants to see each instruction
    count
};
struct NdsFunctionCounters {
    uint64_t services = 0;                      // rounds ended from inside
    uint64_t attention[size_t(FnCause::count)] = {};
    uint64_t left[8] = {};                      // by FnLeave; the exits to the scheduler
    uint64_t nested_irq = 0, nested_swi = 0;
    uint64_t instructions = 0;                  // all, a Thumb BL pair once
    uint64_t interpreted = 0;                   // of them
    uint64_t by_cause[size_t(FnInterpreted::count)] = {};  // halfwords of a pair twice
    uint64_t changed = 0, hooks = 0, native_services = 0;
    uint32_t stack_bytes = 0, stack_levels = 0; // deepest host stack, and the levels then
    uint32_t level_bytes = 0;                   // the most that one level has taken
};
const NdsFunctionCounters& nds_function_counters();
// All counters of this file and of the core's runner, which knows the leaves inside a
// slice (frames_dropped); with the last events
// (leaves, stretches without a body, changes of code) when asked for them.
std::string nds_function_native_json(bool events);
// One line for the report at the end of a run; nothing if it never ran.
void nds_function_native_report();

// Call `hook` each time the function at `pc` (bit 0: Thumb) starts. It returns
// pc to run the function, or where to go on instead. Null removes it.
using NdsFunctionHook = uint32_t (*)(uint32_t pc);
void nds_function_native_hook(uint32_t pc, NdsFunctionHook hook);

// Let `run` do the guest's work whenever the CPU comes to `pc` (bit 0: Thumb), a
// function or not. False: it has not, and the guest's code runs. After true g_cpu
// says where to go on; at the same place it is called again after the next service.
// It pays with runtime_tick. Null removes it.
using NdsFunctionPlace = bool (*)(uint32_t pc);
void nds_function_native_place(uint32_t pc, NdsFunctionPlace run);

// Other functions than those of the build, for tests. Not while the CPU runs.
void nds_function_native_use(const FnBundle& bundle, const NdsFunctionOptions& options);
