#include "function_attention.h"

#include "io.h"
#include "runtime_arm.h"
#include "state.h"

#include <exception>
#include <utility>

extern bool g_nds_insn_stop;

namespace {
std::exception_ptr g_exception;

constexpr FnAttention leave(FnLeave reason) { return {FnAttention::leave, reason}; }
constexpr FnAttention kNeedState{FnAttention::need_state, FnLeave::none};

FnAttention attend(FnRunner& runner, bool state_published) {
    for (;;) {
        if (g_exception) return leave(FnLeave::exception);
        if (nds_event_break_hit() || g_nds_insn_stop) return leave(FnLeave::debug_stop);

        if (g_nds_terminal || nds_cpu_halted(g_nds_active) ||
            nds_dma_cpu_stalled(g_nds_active)) {
            if (!state_published) return kNeedState;
            if (const FnLeave why = runner.service(); why != FnLeave::none) return leave(why);
            continue;
        }

        if (nds_page_tables_stale(g_nds_active)) nds_page_tables_refresh(g_nds_active);
        if (nds_code_notices_pending() && runner.code_changed(nds_take_code_notices()))
            return leave(FnLeave::code_changed);

        if (nds_slice_over()) {
            if (!state_published) return kNeedState;
            if (const FnLeave why = runner.service(); why != FnLeave::none) return leave(why);
            continue;
        }

        if (fn_irq_due()) {
            if (!state_published) return kNeedState;
            const FnStop stop = fn_position();
            runtime_irq_enter(g_cpu.R[15]);
            if (const FnLeave why = runner.run_irq(stop); why != FnLeave::none) return leave(why);
            continue;
        }

        fn_publish_limit();
        return {FnAttention::go_on, FnLeave::none};
    }
}
}  // namespace

FnStop fn_position() {
    return {(g_cpu.R[15] & ~1u) | ((g_cpu.cpsr & CPSR_T_BIT) ? 1u : 0u), g_cpu.R[13],
            g_cpu.cpsr & 0x1Fu};
}

FnAttention fn_attention(FnRunner& runner, bool state_published) noexcept {
    try {
        return attend(runner, state_published);
    } catch (...) {
        fn_store_exception();
        return leave(FnLeave::exception);
    }
}

void fn_store_exception() noexcept {
    // The first one is the cause; anything later comes from leaving.
    if (!g_exception) g_exception = std::current_exception();
    runtime_clear_fast_limit();
}

bool fn_exception_stored() { return g_exception != nullptr; }

void fn_rethrow_exception() {
    if (g_exception) std::rethrow_exception(std::exchange(g_exception, nullptr));
}
