// function_cost.h -- what an instruction costs in generated guest functions and
// in the interpreter between them: two cycles of its CPU, executed or not. The
// two halfwords of a Thumb BL or BLX are one instruction. That is the timing of
// the JIT (arm9_native.cpp), whose SDK also counts such a pair once.
//
// nds_recompile --emit-functions and function_provider.cpp must use the same.
#pragma once

#include "arm_ir.h"
#include "arm_recomp/cost_policy.hpp"

inline constexpr uint32_t kNdsFunctionCycles = 2u;
inline constexpr const char* kNdsFunctionTiming = "timing2";

class NdsFunctionCost : public arm_recomp::CostPolicy {
public:
    uint32_t cycles(const armv4t::Instr& ins, bool) const override {
        return ins.op == armv4t::IrOp::BL_prefix ? 0u : kNdsFunctionCycles;
    }
};
