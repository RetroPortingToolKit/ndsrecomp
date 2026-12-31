// SPDX-License-Identifier: GPL-3.0-or-later
//
// nds_multiply_cycles.inl - internal cycles of an ARM7 multiply
//
// Copyright 2016-2026 melonDS team
// Copyright (c) 2026 Matthew Stanley
//
// Derived from melonDS (https://github.com/melonDS-emu/melonDS), compared at
// commit 068ef39083b4983819ee4ee25c748ff4be59f049. See LICENSE-GPL.
// Taken from it: the operand tests of A_MUL and T_MUL_REG, and the clearing of the
// carry flag (src/ARMInterpreter_ALU.cpp).
//
// Part of runtime_arm.cpp.

// ARM7TDMI early-termination multiply timing. ARM9 uses its separate static
// numI combine, so this runtime value is ignored on that path.
extern "C" uint32_t runtime_mul_cycles(uint32_t v, uint32_t signed_variant,
                                        uint32_t extra) {
    if (g_nds_active == NDS_ARM9) return 1u;
    if (g_cpu.cpsr & CPSR_T_BIT) {
        // melonDS T_MUL_REG tests the original destination operand by unsigned
        // significant bytes and documents C as destroyed (modeled as clear).
        g_cpu.cpsr &= ~CPSR_C_BIT;
        if (v & 0xFF000000u) return 4u;
        if (v & 0x00FF0000u) return 3u;
        if (v & 0x0000FF00u) return 2u;
        return 1u;
    }

    uint32_t m;
    if (signed_variant) {
        if ((v & 0xFFFFFF00u) == 0u || (v & 0xFFFFFF00u) == 0xFFFFFF00u) m = 1u;
        else if ((v & 0xFFFF0000u) == 0u || (v & 0xFFFF0000u) == 0xFFFF0000u) m = 2u;
        else if ((v & 0xFF000000u) == 0u || (v & 0xFF000000u) == 0xFF000000u) m = 3u;
        else m = 4u;
    } else {
        if ((v & 0xFFFFFF00u) == 0u) m = 1u;
        else if ((v & 0xFFFF0000u) == 0u) m = 2u;
        else if ((v & 0xFF000000u) == 0u) m = 3u;
        else m = 4u;
    }
    return m + extra;
}
