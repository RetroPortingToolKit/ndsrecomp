// function_attention.h -- what a provider that keeps guest functions on the
// host stack asks at a guest instruction boundary when its fuel is used up or
// g_nds_fast_limit is zero. runtime_should_yield_slow cannot serve it: it never
// looks at IRQs and it sets the unwind flag. Nothing here touches that flag.
//
// All of this works on the active CPU.
#pragma once

#include "guest_pages.h"

#include <cstdint>

// Why host frames are dropped. State is complete in g_cpu in every case.
enum class FnLeave : uint8_t {
    none,
    // Unwind to the outermost runner, which goes on in the same slice.
    thread_switch,
    code_changed,
    depth,
    // Exit to scheduler_run_until.
    limit_reached,
    cpu_halted,
    debug_stop,
    exception,
};
constexpr bool fn_leave_is_exit(FnLeave leave) { return leave >= FnLeave::limit_reached; }

// Where a nested runner has to stop: an identity, taken before the exception is
// entered or the call is made. Bit 0 of pc is CPSR.T.
struct FnStop {
    uint32_t pc;
    uint32_t sp;
    uint32_t mode;
    bool operator==(const FnStop&) const = default;
};
FnStop fn_position();   // of g_cpu now

// What the function runner supplies. Any of these may throw.
class FnRunner {
public:
    virtual ~FnRunner() = default;
    // Finish the slice and round and begin the next ones, in place. Comes back
    // with a new slice of the same CPU, or with the reason to leave.
    virtual FnLeave service() = 0;
    // Compare the bound functions the notices name with their snapshots. True
    // when one really differs; it is unbound then.
    virtual bool code_changed(const NdsCodeNotices& notices) = 0;
    // The IRQ is entered: g_cpu is at its vector. Run until `stop`.
    virtual FnLeave run_irq(const FnStop& stop) = 0;
};

struct FnAttention {
    enum Action : uint8_t {
        go_on,        // the limit is published (or stays 0, see below)
        need_state,   // publish all registers, flags and R15, then ask again
        leave,        // publish them if that is not done yet, and return
    } action;
    FnLeave reason;   // for `leave`
};
// Deal with everything that is due, in this order: stored exception or debug
// stop; halt, DMA stall or terminal halt; stale page tables and changed code; end
// of the slice; IRQ. Each may make another one due, so it starts again after every
// action.
//
// A caller that keeps registers in host variables asks with state_published
// false first, which costs it nothing when nothing is due, and reloads them all
// after a call with true. After go_on it takes the new limit; a limit of 0 then
// means "ask again after every instruction" (NDS_CYCLE_FAST_LIMIT=0 and
// NDS_CPU_FAST_POLL=0 do that).
FnAttention fn_attention(FnRunner& runner, bool state_published) noexcept;

// Set the limit to the end of the slice unless something is due. Unlike
// publish_fast_limit it does so while an IRQ is pending but masked; every
// instruction that can unmask one drops the limit (runtime_msr_cpsr,
// runtime_exception_return, runtime_restore_cpsr_from_spsr).
bool fn_publish_limit();
// An IRQ is pending and not masked.
bool fn_irq_due();

// No C++ exception may cross a generated frame. A callback catches it, stores it
// and asks for attention, which leaves; the outermost runner throws it again.
void fn_store_exception() noexcept;   // inside a catch block
bool fn_exception_stored();
void fn_rethrow_exception();          // does nothing when none is stored
