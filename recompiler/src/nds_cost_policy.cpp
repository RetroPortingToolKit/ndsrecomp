// SPDX-License-Identifier: GPL-3.0-or-later
//
// nds_cost_policy.cpp - DS cycle costs in generated code
//
// Copyright 2016-2026 melonDS team
// Copyright (c) 2026 Matthew Stanley
//
// Derived from melonDS (https://github.com/melonDS-emu/melonDS), compared at
// commit 068ef39083b4983819ee4ee25c748ff4be59f049. See LICENSE-GPL.
// Taken from it: how the cost of an instruction is put together from its code
// fetch (numC), its data accesses (numD) and its internal cycles (numI), as in
// AddCycles_C, _CI, _CD and _CDI in src/ARM.h and src/ARM.cpp, and the pipeline
// refill of JumpTo in src/ARM.cpp. The table of internal cycles is in
// support/nds_instruction_cycles.h.
//
// The same bank can run on either CPU, so every charge holds an ARM9 and an ARM7
// expression. The runtime functions they call are declared in
// armv4t/nds_cycles.h. Any change to the text printed here changes generated
// code; see codegen_identity.h.
#include "nds_cost_policy.h"

#include <cstdio>
#include <string>

#include "arm_ir.h"
#include "nds_instruction_cycles.h"

namespace {

using arm_recomp::CostExit;
using arm_recomp::CostTransfer;
using armv4t::Instr;
using armv4t::IrOp;

std::string hex(uint32_t v) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08Xu", static_cast<unsigned>(v));
    return text;
}

std::string name(const char* prefix, uint32_t pc) {
    char text[24];
    std::snprintf(text, sizeof text, "%s_%08X", prefix,
                  static_cast<unsigned>(pc));
    return text;
}

// The account of one instruction. The ARM7 needs the first, the ARM9 the
// others; the unused part is dead code once the CPU is known.
std::string cyc(uint32_t pc) { return name("_cyc", pc); }
std::string code(uint32_t pc) { return name("_code", pc); }
std::string data(uint32_t pc) { return name("_data", pc); }
std::string internal(uint32_t pc) { return name("_int", pc); }

// The cost of this instruction's own fetch. pc and the instruction set are
// fixed here, so the cost for each kind of memory is a constant, and the
// runtime only picks the one in force. The result is runtime_code_cycles(pc);
// runner/tests/code_cycles_fold_test.cpp checks that. beads-yjp.70 phase 2A.
std::string code_fetch(const Instr& ins, uint32_t pc) {
    return "nds_code_numc(" + hex(pc) + ", NDS_ARM9_CODE_K(" + hex(pc) + ", " +
           (ins.thumb ? "1" : "0") + "))";
}

// An instruction other than a branch that writes the PC. TST, TEQ, CMP and CMN
// have no destination.
bool writes_pc(const Instr& ins) {
    switch (ins.op) {
        case IrOp::AND: case IrOp::EOR: case IrOp::SUB: case IrOp::RSB:
        case IrOp::ADD: case IrOp::ADC: case IrOp::SBC: case IrOp::RSC:
        case IrOp::ORR: case IrOp::MOV: case IrOp::BIC: case IrOp::MVN:
        case IrOp::LDR: case IrOp::LDRB: case IrOp::LDRH:
        case IrOp::LDRSB: case IrOp::LDRSH:
            return ins.rd == 15u;
        case IrOp::LDM:
            // An empty list loads the PC as well.
            return ins.block.reg_list == 0u ||
                   (ins.block.reg_list & (1u << 15)) != 0u;
        default:
            return false;
    }
}

std::string combine(const std::string& code_cost, const std::string& cyc_cost,
                    const std::string& data_cost,
                    const std::string& internal_cost, bool has_data,
                    bool arm7_load, const std::string& target) {
    std::string s = "g_nds_active == NDS_ARM9 ? arm9_cycle_combine(" +
                    code_cost + ", " + data_cost + ", " + internal_cost + ", " +
                    (has_data ? "1u" : "0u") + ")";
    if (!target.empty()) s += " + arm9_refill_cycles(" + target + ")";
    s += " : arm7_cycle_combine(" + cyc_cost + ", " + data_cost + ", " +
         (arm7_load ? "1u" : "0u") + ", (" + internal_cost + " != 0u))";
    // The flat ARM7 cost of an ALU write to the PC already has its refill
    // (execute below). arm7_cycle_combine drops the flat cost of a load, so a
    // load of the PC needs the real one here.
    if (!target.empty() && has_data)
        s += " + arm7_refill_cycles(" + target + ")";
    return s;
}

// A taken branch pays the refill at its target and nothing for its own fetch.
std::string branch(const std::string& target) {
    return "g_nds_active == NDS_ARM9 ? arm9_refill_cycles(" + target +
           ") : arm7_refill_cycles(" + target + ")";
}

class NdsCostPolicy final : public arm_recomp::CostPolicy {
public:
    std::string open(const Instr& ins, uint32_t pc,
                     const std::string& indent) const override {
        return indent + "uint32_t " + cyc(pc) + " = 1u;\n" +
               indent + "uint32_t " + code(pc) + " = " + code_fetch(ins, pc) +
               ";\n" +
               indent + "uint32_t " + data(pc) + " = 0u;\n" +
               indent + "uint32_t " + internal(pc) + " = 0u;\n";
    }

    std::string execute(const Instr& ins, uint32_t pc,
                        const std::string& indent) const override {
        // runtime_swi charges a SWI.
        if (ins.op == IrOp::SWI) return {};
        uint32_t fixed = armv4t::instr_cycle_base(ins.op);
        if (nds_cycles::shifts_by_register(ins)) fixed += 1u;
        if (writes_pc(ins)) fixed += 2u;  // refill
        return indent + cyc(pc) + " = " + literal(fixed) + ";\n" +
               indent + internal(pc) + " = " +
               literal(nds_cycles::arm9_internal_cost(ins)) + ";\n";
    }

    std::string transfer(const Instr&, uint32_t pc, const CostTransfer& t,
                         const std::string& indent) const override {
        return indent + "{ uint32_t _m = runtime_mem_cycles(" + t.address +
               ", " + literal(t.bytes) + ", " + (t.sequential ? "1u" : "0u") +
               "); " + cyc(pc) + " += _m; " + data(pc) + " += _m; }\n";
    }

    std::string multiply(const Instr& ins, uint32_t pc,
                         const std::string& indent) const override {
        // The ARM7 stops early on this register: Rs, but the old value of the
        // destination in Thumb state.
        const unsigned reg = ins.thumb ? ins.rm : ins.rs;
        bool is_signed = true;
        unsigned extra = 0u;
        switch (ins.op) {
            case IrOp::MUL: is_signed = !ins.thumb; break;
            case IrOp::MLA: extra = 1u; break;
            case IrOp::UMULL: is_signed = false; extra = 1u; break;
            case IrOp::UMLAL: is_signed = false; extra = 2u; break;
            case IrOp::SMULL: extra = 1u; break;
            case IrOp::SMLAL: extra = 2u; break;
            default: return {};
        }
        return indent + cyc(pc) + " += runtime_mul_cycles(g_cpu.R[" +
               std::to_string(reg) + "], " + (is_signed ? "1u" : "0u") + ", " +
               literal(extra) + ");\n";
    }

    std::string settle(const Instr&, uint32_t pc,
                       const std::string& indent) const override {
        // All of them: the ARM9 expression does not read the first.
        return indent + cyc(pc) + " = 0u; " + code(pc) + " = 0u; " + data(pc) +
               " = 0u; " + internal(pc) + " = 0u;\n";
    }

    std::string total(const Instr& ins, uint32_t pc, CostExit exit,
                      const std::string& target) const override {
        if (exit == CostExit::Branch) return branch(target);
        const bool has_data = nds_cycles::has_data(ins.op);
        if (exit == CostExit::ExceptionReturn && !has_data)
            return "g_nds_active == NDS_ARM9 ? arm9_cycle_combine(" + code(pc) +
                   ", " + data(pc) + ", " + internal(pc) +
                   ", 0u) + arm9_refill_cycles(" + target + ") : (1u + " +
                   code(pc) + " + arm7_refill_cycles(" + target + "))";
        return combine(code(pc), cyc(pc), data(pc), internal(pc), has_data,
                       nds_cycles::arm7_is_load(ins.op), target);
    }

    std::string unopened(const Instr& ins, uint32_t pc, CostExit exit,
                         const std::string& target) const override {
        if (exit == CostExit::Branch) return branch(target);
        return combine(code_fetch(ins, pc), "1u", "0u", "0u", false, false, "");
    }
};

}  // namespace

const arm_recomp::CostPolicy& nds_cost_policy() {
    static const NdsCostPolicy policy;
    return policy;
}
