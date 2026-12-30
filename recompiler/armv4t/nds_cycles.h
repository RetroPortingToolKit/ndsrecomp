// SPDX-License-Identifier: GPL-3.0-or-later
//
// nds_cycles.h - DS cycle costs that generated code computes inline
//
// Copyright 2016-2026 melonDS team
// Copyright (c) 2026 Matthew Stanley
//
// Derived from melonDS (https://github.com/melonDS-emu/melonDS), compared at
// commit 068ef39083b4983819ee4ee25c748ff4be59f049. See LICENSE-GPL.
// Taken from it: the cost of each kind of memory on both CPUs, with the ARM9's
// nonsequential penalty and averaged cache costs (src/NDS.cpp, src/CP15.cpp), the
// code cost that a jump latches (ARMv5::JumpTo in src/ARM.cpp), and how code, data
// and internal cycles combine (AddCycles_C, _CI, _CD and _CDI in src/ARM.h).
//
// Included only by runtime_arm.h, which declares the state used here. Generated
// banks and live shards compile it in.
#pragma once

// ── Per-instruction cycle cost (memory + multiply) ─────────────────
// Generated code computes the fixed part of an instruction's cost
// statically (instr_cycle_base + shift/PC-write surcharges) and adds
// these runtime-dependent parts as it executes, then ticks the total
// once at the instruction boundary. `runtime_mem_cycles` returns the
// N/S access cost for the active bus region; `runtime_mul_cycles`
// returns the ARM7TDMI multiply operand wait. Both mirror the IR
// interpreter (the timing oracle) exactly. `width` is 1/2/4 bytes;
// `sequential`/`signed_variant` are 0/1 flags.
//
// FUSED TIMED ACCESS (beads-yjp.70 phase 2 B). Generated code calls
// runtime_mem_cycles(ea,...) and then bus_read/write_*(ea) back to back for
// every guest load/store, so BOTH have to be inline or the pair costs two
// out-of-line calls and two region decodes per access. The bus half already
// was (nds_busf_classify above); this is the timing half. The common cases
// are reproduced here from published DATA only:
//
//   ARM9: ITCM / DTCM (g_memt_* mirrors of the PROGRAMMED TCM span),
//         D-cacheable (one load + bit test in the page-granular CP15
//         bitmap), main RAM, palette+VRAM, generic uncached.
//   ARM7: main RAM (16-bit bus), VRAM, and every "fast" 32-bit-bus region
//         (BIOS / WRAM / I/O / void), which is a constant 1.
//
// Everything whose cost depends on live I/O registers — the GBA slot
// (EXMEMCNT waitstates + slot ownership) and the ARM7 Wi-Fi window
// (WIFIWAITCNT + POWCNT7) — falls through to runtime_mem_cycles_slow, as
// does every access while the mem-timing profile build is selected or
// while the CP15 regions are in a sub-page encoding the bitmap cannot
// represent (g_cp15_class_ready == 0).
//
// This is ONE model with two spellings, never two models: the fallback in
// runner/src/nds_bus_cycles.inl is the same arithmetic, and
// runner/tests/mem_timing_test.cpp sweeps every region boundary for widths
// 1/2/4, seq 0/1, both CPUs and several CP15 configurations asserting this
// path == runtime_mem_cycles_reference() exactly. NO guest-visible cycle
// value changes.
uint32_t runtime_mem_cycles_slow(uint32_t addr, uint32_t width,
                                 uint32_t sequential);
// Per-CPU last data-access address; arm7_cycle_combine reads it. Published
// as DATA so the inline path records it without a call.
extern uint32_t g_last_data_addr[2];
// TCM placement as the data-timing model sees it (NOT the g_busf_* window
// bounds, which are clamped to the allocated backing). Republished by
// bus_fast_refresh() from every path that can move TCM.
extern uint32_t g_memt_itcm_limit;   // itcm_enable ? itcm_size : 0
extern uint32_t g_memt_dtcm_base;
extern uint32_t g_memt_dtcm_size;    // dtcm_enable ? dtcm_size : 0
// Page-granular (4 KiB) CP15 cacheability: bit (page & 7) of byte
// [page >> 3], page = addr >> 12. Rebuilt from cp15.cpp on CP15
// control/cacheability/region writes. g_cp15_class_ready == 0 means the
// programmed regions are not page-granular and every consumer must use the
// reference MPU walk instead.
extern uint8_t g_cp15_dcache_page[1u << 17];
extern uint8_t g_cp15_icache_page[1u << 17];
extern uint32_t g_cp15_class_ready;

#ifdef NDS_RUNTIME_ABI_SHIMS
uint32_t runtime_mem_cycles(uint32_t addr, uint32_t width,
                            uint32_t sequential);
#else
NDS_MACHINERY_INLINE uint32_t runtime_mem_cycles(uint32_t addr, uint32_t width,
                                                 uint32_t sequential) {
#if defined(NDS_PROFILE_MEM_TIMING)
    // The profile build counts every access by region; keep one code path.
    return runtime_mem_cycles_slow(addr, width, sequential);
#else
    if (g_nds_active == NDS_ARM9) {
        g_last_data_addr[0] = addr;
        if (addr < g_memt_itcm_limit) return 1u;              // ITCM
        if (g_memt_dtcm_size != 0u && addr >= g_memt_dtcm_base &&
            addr - g_memt_dtcm_base < g_memt_dtcm_size)
            return 1u;                                        // DTCM
        if (!g_cp15_class_ready)
            return runtime_mem_cycles_slow(addr, width, sequential);
        {
            const uint32_t page = addr >> 12u;
            if ((g_cp15_dcache_page[page >> 3u] >> (page & 7u)) & 1u)
                return sequential ? 1u : 3u;                  // averaged D-cache
        }
        if (addr - 0x08000000u < 0x03000000u)                 // GBA slot: EXMEMCNT
            return runtime_mem_cycles_slow(addr, width, sequential);
        {
            const uint32_t main_ram = (addr - 0x02000000u) < 0x01000000u;
            const uint32_t pal_vram = (addr - 0x05000000u) < 0x02000000u;
            // Costs for an ARM9 at twice the bus clock, scaled to its real rate.
            if (sequential) return ((main_ram || pal_vram) ? 4u : 2u) << (NDS_ARM9_CLOCK_SHIFT - 1);
            if (width >= 4u) return (main_ram ? 18u : (pal_vram ? 10u : 8u)) << (NDS_ARM9_CLOCK_SHIFT - 1);
            return (main_ram ? 16u : 8u) << (NDS_ARM9_CLOCK_SHIFT - 1);
        }
    }
    g_last_data_addr[1] = addr;
    // ARM7. melonDS: single 8/16-bit transfers always cost the region's N16;
    // only 32-bit transfers see N32/S32 (16-bit bus => N32=N16+S16,
    // S32=2*S16).
    if (addr - 0x02000000u < 0x01000000u)                     // main RAM {8,1,16}
        return (width >= 4u) ? (sequential ? 2u : 9u) : 8u;
    if (addr - 0x06000000u < 0x01000000u)                     // VRAM {1,1,16}
        return (width >= 4u) ? 2u : 1u;
    if (addr - 0x04800000u < 0x00010000u ||                   // Wi-Fi: WIFIWAITCNT
        addr - 0x08000000u < 0x03000000u)                     // GBA slot: EXMEMCNT
        return runtime_mem_cycles_slow(addr, width, sequential);
    return 1u;                       // BIOS / WRAM / I/O / void {1,1,32}
#endif
}
#endif  // NDS_RUNTIME_ABI_SHIMS

uint32_t runtime_mul_cycles(uint32_t rs_value, uint32_t signed_variant,
                            uint32_t extra);

// Code-FETCH memory timing for the instruction at `pc` on the active CPU, in
// that CPU's cycle units (ARM9 = 2x system). Charged per retired instruction on
// TOP of the exec/data cost (which is what runtime_tick already accounts for),
// from the always-on per-instruction path (runtime_insn_fp for banks, the Tier-3
// loop). Models the ARM9's region N/S bus timing + ITCM + CP15 I-cache; the ARM9
// has no sequential-fetch speedup when uncached, so the region's fetch cost is
// charged per instruction. ARM7 returns 0 for now (its timing lands separately).
// See docs/scheduler_design.md "Cycle-model design".
uint32_t runtime_code_cycles(uint32_t pc);

// ── Inline ARM9 code-fetch cost (beads-yjp.70 phase 2A) ─────────────────
//
// runtime_code_cycles() was called once per emitted instruction (13,180
// calls in one MPH ARM9 bank) and cost 7.3% of the emulation thread. For a
// FIXED pc and instruction-set state its result is a pure function of ONE
// small dynamic quantity — the ARM9 code-timing class in force for that
// fetch — because every other input is static per pc:
//
//   * the Thumb "free second half" rule (numC = 0 for an odd halfword) is
//     decided by pc & 2 and the body's ISA, both compile-time constants;
//   * the I-cache line term ((pc + (thumb?4:8)) & 0x1F) ? 1 : 3 is a
//     function of pc alone;
//   * ITCM = 1, main RAM = 18, other = 8 are constants.
//
// So the four possible values — indexed by the Arm9CodeTiming class
// (Itcm=0, Cached=1, MainRam=2, Other=3) — are known at CODEGEN time and
// pack into one 32-bit literal, one byte per class: NDS_ARM9_CODE_K below.
// The whole per-instruction cost then becomes "select one byte of a
// literal with the current class", and the class is read from three
// published words instead of being re-derived per instruction:
//
//   g_arm9_code_class_shift  8 * the class LATCHED for the executing code
//                            region (melonDS ARMv5::RegionCodeCycles, a
//                            JumpTo snapshot — see arm9_latch_code_timing).
//   g_arm9_itcm_code_limit   itcm_enable ? itcm_size : 0. CodeRead32 checks
//                            the LIVE ITCM mapping before RegionCodeCycles,
//                            so this test is per-address, not latched.
//   g_arm9_code_pub_gen      the g_cp15_timing_generation the two words
//                            above were published for; 0 = "not published".
//                            Every CP15 write that can move the timing map
//                            bumps the generation, and a savestate import
//                            zeroes this, so a mismatch is the complete
//                            invalidation signal: on mismatch the inline
//                            path falls back to the ORIGINAL out-of-line
//                            runtime_code_cycles(), which republishes.
//
// This is a fold of the code-fetch DERIVATION only. It deliberately does
// NOT fold cycles across a straight-line run: runtime_tick() is the IRQ /
// PPU boundary, so summing several instructions' costs into one tick would
// move guest-visible interrupt delivery. Per-instruction ticks are
// unchanged; only the cost of computing numC moves.
extern uint32_t g_last_code_pc[2];
extern uint32_t g_cp15_timing_generation;
extern uint32_t g_arm9_code_pub_gen;
extern uint32_t g_arm9_code_class_shift;
extern uint32_t g_arm9_itcm_code_limit;
// Drop the publication (used by the CP15 savestate import, which restores a
// generation counter and so could otherwise re-validate a stale publish).
void arm9_code_fast_invalidate(void);

// The per-(pc, ISA) packed numC table. Byte i is numC for Arm9CodeTiming
// class i. ZERO is the "Thumb odd halfword" sentinel (numC = 0 for every
// class); no real table is 0 because byte 0 (ITCM) is always 1.
#define NDS_ARM9_CODE_K(pc, thumb)                                          \
    ((((thumb) != 0) && (((pc) & 2u) != 0u))                                \
        ? 0u                                                                \
        : (0x08120001u |                                                    \
           (((((pc) + (((thumb) != 0) ? 4u : 8u)) & 0x1Fu) != 0u)           \
                ? 0x0100u : 0x0300u)))

// Per-instruction code-fetch cost. `k` MUST be NDS_ARM9_CODE_K(pc, thumb)
// for this instruction (a compile-time constant). Returns exactly what
// runtime_code_cycles(pc) returns — pinned by
// runner/tests/code_cycles_fold_test.cpp over every class, ISA and pc
// parity. The ARM7 branch is the unchanged call (its result is live at the
// exception-return tick site, and its g_last_code_pc[1] store is read by
// arm7_cycle_combine); under -DNDS_STATIC_CPU it folds away entirely, so an
// ARM9 bank keeps only the fast path and an ARM7 bank keeps only the call.
NDS_HOT_INLINE uint32_t nds_code_numc(uint32_t pc, uint32_t k) {
    if (g_nds_active != NDS_ARM9) return runtime_code_cycles(pc);
    if (g_arm9_code_pub_gen != g_cp15_timing_generation)
        return runtime_code_cycles(pc);
    g_last_code_pc[0] = pc;
    if (k == 0u) return 0u;                       // Thumb odd halfword
    if (pc < g_arm9_itcm_code_limit) return 1u;   // live ITCM mapping
    return (k >> g_arm9_code_class_shift) & 0xFFu;
}

// Taken-branch / PC-write pipeline refill. `target` includes the destination
// ISA in bit 0 (Thumb when set); each helper returns its CPU's clock units.
uint32_t arm7_refill_cycles(uint32_t target);
uint32_t arm9_refill_cycles(uint32_t target);

// ARM9 per-instruction cycle COMBINE — melonDS's exact AddCycles_C /
// AddCycles_CI / AddCycles_CD / AddCycles_CDI model (ARM.h). Given this
// instruction's numC (this instruction's OWN code-fetch cost, i.e.
// runtime_code_cycles(pc) at ITS pc — not a branch target), numD (the sum
// of every runtime_mem_cycles() this instruction made — 0 for non-memory
// ops), numI (the static ARM9 internal-cycle count: +1 register-specified
// shift, flat 1/3 for the classic MUL family by the S bit, +2 MCR, +3
// MRC — computed at codegen time from the decoded instruction) and
// has_data (nonzero for LDR/STR/LDM/STM/LDRD/STRD/SWP/SWPB), returns:
//   has_data:  max(numC + numD - 6, max(numC, numD))   -- CD/CDI: loads
//              and stores add NO internal cycles; the first ~6 ARM9 cycles of
//              the data access overlap the code fetch already in flight.
//   !has_data: numI ? numC + numI : numC                -- CI, else C.
// A taken branch / any PC write additionally adds arm9_refill_cycles(target)
// for the pipeline refill — that term is NOT part of this function (it
// depends on the branch target, which codegen adds separately at the
// branch/PC-write tick sites); this returns only the instruction's own
// class cost. ARM9 only — every codegen tick site's ARM7 branch is the
// ORIGINAL flat _cyc expression, verbatim; this is never called for ARM7.
static inline uint32_t arm9_cycle_combine(uint32_t numC, uint32_t numD,
                                          uint32_t numI,
                                          uint32_t has_data) {
    if (has_data) {
        const uint32_t floor_v = numC > numD ? numC : numD;
        const uint32_t sum = numC + numD;
        const uint32_t overlap = sum > 6u ? sum - 6u : 0u;
        return overlap > floor_v ? overlap : floor_v;
    }
    return numI ? numC + numI : numC;
}
uint32_t arm7_cycle_combine(uint32_t flat_cycles, uint32_t numD,
                            uint32_t is_load, uint32_t has_internal);
