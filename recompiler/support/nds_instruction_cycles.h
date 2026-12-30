// SPDX-License-Identifier: GPL-3.0-or-later
//
// nds_instruction_cycles.h - what each instruction costs besides its bus accesses
//
// Copyright 2016-2026 melonDS team
// Copyright (c) 2026 Matthew Stanley
//
// Derived from melonDS (https://github.com/melonDS-emu/melonDS), compared at
// commit 068ef39083b4983819ee4ee25c748ff4be59f049. See LICENSE-GPL.
// Taken from it: which instructions have a data access, an internal cycle or
// both (AddCycles_C, _CI, _CD and _CDI in src/ARM.h and src/ARM.cpp), and the
// ARM9 internal cycles of the multiplies (src/ARMInterpreter_ALU.cpp), MCR and
// MRC (src/ARMInterpreter.cpp).
//
// The recompiler (src/nds_cost_policy.cpp) and the runner's interpreter tier
// (runner/src/tier3.cpp) both use this table.
#pragma once

#include <cstdint>

#include "arm_ir.h"

namespace nds_cycles {

inline bool shifts_by_register(const armv4t::Instr& in) {
    return in.op2.kind == armv4t::Op2::Kind::Shifted &&
           in.op2.shifted.by_register;
}

// The multiplies whose ARM7 cost depends on an operand. The ARMv5 halfword
// multiplies take a single ARM9 cycle and are not among them.
inline bool is_multiply(armv4t::IrOp op) {
    switch (op) {
        case armv4t::IrOp::MUL: case armv4t::IrOp::MLA:
        case armv4t::IrOp::UMULL: case armv4t::IrOp::UMLAL:
        case armv4t::IrOp::SMULL: case armv4t::IrOp::SMLAL:
            return true;
        default:
            return false;
    }
}

// Loads and read-modify-writes, which cost the ARM7 one internal cycle that
// stores do not have.
inline bool arm7_is_load(armv4t::IrOp op) {
    switch (op) {
        case armv4t::IrOp::LDR: case armv4t::IrOp::LDRB:
        case armv4t::IrOp::LDRH: case armv4t::IrOp::LDRSB:
        case armv4t::IrOp::LDRSH: case armv4t::IrOp::LDM:
        case armv4t::IrOp::LDRD: case armv4t::IrOp::SWP:
        case armv4t::IrOp::SWPB:
            return true;
        default:
            return false;
    }
}

inline bool has_data(armv4t::IrOp op) {
    switch (op) {
        case armv4t::IrOp::STR: case armv4t::IrOp::STRB:
        case armv4t::IrOp::STRH: case armv4t::IrOp::STM:
        case armv4t::IrOp::STRD:
            return true;
        default:
            return arm7_is_load(op);
    }
}

inline bool arm7_has_internal(const armv4t::Instr& in) {
    return shifts_by_register(in) || is_multiply(in.op);
}

// Independent of the operands, unlike the ARM7's multiplies.
inline uint32_t arm9_internal_cost(const armv4t::Instr& in) {
    uint32_t n = shifts_by_register(in) ? 1u : 0u;
    if (is_multiply(in.op)) n += in.set_flags ? 3u : 1u;
    else if (in.op == armv4t::IrOp::MCR) n += 2u;
    else if (in.op == armv4t::IrOp::MRC) n += 3u;
    return n;
}

}  // namespace nds_cycles
