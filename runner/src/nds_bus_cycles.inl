// SPDX-License-Identifier: GPL-3.0-or-later
//
// nds_bus_cycles.inl - DS memory and code-fetch costs
//
// Copyright 2016-2026 melonDS team
// Copyright (c) 2026 Matthew Stanley
//
// Derived from melonDS (https://github.com/melonDS-emu/melonDS), compared at
// commit 068ef39083b4983819ee4ee25c748ff4be59f049. See LICENSE-GPL.
// Taken from it: the cost of each region on both CPUs, with bus width and wait
// states (src/NDS.cpp), the ARM9's cached costs and the code cost that a jump
// latches (src/CP15.cpp, ARMv5::JumpTo in src/ARM.cpp), the pipeline refills
// (JumpTo), and the ARM7's overlap of code and data accesses (ARMv4::AddCycles_C,
// _CI, _CD and _CDI in src/ARM.cpp).
//
// Part of bus.cpp, included at its end.

// ARM7 (ARMv4T) region N/S bus timings, ported from melonDS's effective model
// (NDS::InitTimings / NDS::SetARM7RegionTimings â€” third_party/melonDS/src/NDS.cpp).
// Unlike the uncached ARM9, the ARM7 has NO +3 nonseq CPU penalty and (mostly)
// no 32-bit-bus splitting: BIOS, shared+ARM7 WRAM and I/O are true 32-bit-bus
// regions with N=S=1 ("fast", matches the recompiler's static ARMv4T cost table,
// which was tuned against a uniform-speed GBA-style bus). Only main RAM (16-bit
// bus, N16=8/S16=1) and VRAM (16-bit bus, N16=S16=1 but N32/S32 split) diverge
// from "fast". `n16`/`s16` are the raw bus timings; `bus16` selects the 16-bit
// N32/S32-splitting rule (melonDS: N32=N16+S16, S32=S16+S16) vs the 32-bit
// rule (N32=N16, S32=S16).
struct Arm7Region { uint32_t n16, s16; uint8_t bus_width; };
inline Arm7Region arm7_region(uint32_t addr) {
    if (addr >= 0x02000000u && addr < 0x03000000u)
        return {8u, 1u, 16u};                              // main RAM, 16-bit bus
    if (addr >= 0x06000000u && addr < 0x07000000u)
        return {1u, 1u, 16u};                              // VRAM (ARM7 slot), 16-bit bus
    if (addr >= 0x04800000u && addr < 0x04810000u) {
        // Powered-off Wi-Fi is a fast 32-bit void region. Powered on, its two
        // 32 KiB halves are independent 16-bit buses configured by
        // WIFIWAITCNT (melonDS NDS::UpdateWifiTimings).
        if (!(nds_powercontrol7() & 0x0002u)) return {1u, 1u, 32u};
        static constexpr uint8_t n[4] = {10u, 8u, 6u, 18u};
        const uint16_t wait = nds_wifiwaitcnt();
        if (addr < 0x04808000u)
            return {n[wait & 3u], (wait & 0x0004u) ? 4u : 6u, 16u};
        return {n[(wait >> 3u) & 3u], (wait & 0x0020u) ? 4u : 10u, 16u};
    }
    if (addr >= 0x08000000u && addr < 0x0A000000u) {
        // GBA ROM timings apply only while ARM7 owns the slot (EXMEMCNT.7).
        const uint16_t ex = nds_exmemcnt(1);
        if (!(ex & 0x0080u)) return {1u, 1u, 32u};
        static constexpr uint8_t n[4] = {10u, 8u, 6u, 18u};
        return {n[(ex >> 2u) & 3u], (ex & 0x10u) ? 4u : 6u, 16u};
    }
    if (addr >= 0x0A000000u && addr < 0x0B000000u) {
        const uint16_t ex = nds_exmemcnt(1);
        if (!(ex & 0x0080u)) return {1u, 1u, 32u};
        static constexpr uint8_t n[4] = {10u, 8u, 6u, 18u};
        return {n[ex & 3u], n[ex & 3u], 8u};
    }
    return {1u, 1u, 32u};                                  // BIOS / WRAM / IO / void
}

inline uint32_t arm7_n32(const Arm7Region& r) {
    return r.bus_width == 32u ? r.n16
         : r.bus_width == 16u ? r.n16 + r.s16
                              : r.n16 + 3u * r.s16;
}
inline uint32_t arm7_s32(const Arm7Region& r) {
    return r.bus_width == 32u ? r.s16
         : r.bus_width == 16u ? 2u * r.s16
                              : 4u * r.s16;
}

// The uncached ARM9 costs below are written for an ARM9 at twice the bus
// clock; a faster ARM9 waits proportionally longer for the same bus.
constexpr uint32_t arm9_bus_clocks(uint32_t at_twice_bus) {
    return at_twice_bus << (NDS_ARM9_CLOCK_SHIFT - 1);
}

enum class Arm9CodeTiming : uint8_t { Itcm, Cached, MainRam, Other };
struct Arm9CodeTimingCache {
    uint32_t page = 0xFFFFFFFFu;
    uint32_t cp15_generation = 0u;
    Arm9CodeTiming timing = Arm9CodeTiming::Other;
};
Arm9CodeTimingCache g_arm9_code_timing{};
Arm9CodeTiming g_arm9_region_code_timing = Arm9CodeTiming::Other;
bool g_arm9_region_code_timing_valid = false;

// ── Published ARM9 code-fetch class (beads-yjp.70 phase 2A) ────────────
// Generated code selects its per-instruction numC from a codegen-time
// packed constant using these three words instead of calling
// runtime_code_cycles() — see NDS_ARM9_CODE_K / nds_code_numc in
// recompiler/armv4t/nds_cycles.h for the contract. They are published
// wherever the latched class is (re)established, and invalidated by
// setting g_arm9_code_pub_gen to a value that cannot match
// g_cp15_timing_generation (which is never 0).
extern "C" {
uint32_t g_arm9_code_pub_gen = 0u;
uint32_t g_arm9_code_class_shift = 0u;
uint32_t g_arm9_itcm_code_limit = 0u;
}

static void arm9_code_fast_publish() {
    g_arm9_itcm_code_limit = g_cp15.itcm_enable ? g_cp15.itcm_size : 0u;
    if (!g_arm9_region_code_timing_valid) {
        g_arm9_code_pub_gen = 0u;
        return;
    }
    // The latched region class is only ever Cached/MainRam/Other (ITCM is
    // decided per-address against g_arm9_itcm_code_limit), but byte 0 of
    // the packed table carries the ITCM cost anyway, so even a class-0
    // shift would select the right value.
    g_arm9_code_class_shift =
        8u * static_cast<uint32_t>(g_arm9_region_code_timing);
    g_arm9_code_pub_gen = g_cp15_timing_generation;
}

extern "C" void arm9_code_fast_invalidate(void) { g_arm9_code_pub_gen = 0u; }

static void reset_arm9_code_timing() {
    g_arm9_code_timing = {};
    g_arm9_region_code_timing = Arm9CodeTiming::Other;
    g_arm9_region_code_timing_valid = false;
    g_arm9_code_pub_gen = 0u;
}

Arm9CodeTiming arm9_code_timing(uint32_t addr) {
    const uint32_t page = addr & ~0xFFFu;
    if (g_arm9_code_timing.page == page &&
        g_arm9_code_timing.cp15_generation == g_cp15_timing_generation)
        return g_arm9_code_timing.timing;
    Arm9CodeTiming timing;
    if (cp15_code_cacheable(page))
        timing = Arm9CodeTiming::Cached;
    else if (page >= 0x02000000u && page < 0x03000000u)
        timing = Arm9CodeTiming::MainRam;
    else
        timing = Arm9CodeTiming::Other;
    g_arm9_code_timing = {page, g_cp15_timing_generation, timing};
    return timing;
}

// melonDS snapshots MemTimings[addr>>12][0] into ARMv5::RegionCodeCycles in
// JumpTo(). CP15 writes update MemTimings, but a straight-line prefetch stream
// keeps using that snapshot until the next control transfer refills the
// pipeline. Preserve the same distinction between the live CP15 map above and
// the timing latched for the currently executing code region.
Arm9CodeTiming arm9_current_code_timing(uint32_t addr) {
    // CodeRead32 checks the live ITCM mapping before RegionCodeCycles, so TCM
    // placement/enabling takes effect without waiting for a branch.
    if (g_cp15.itcm_enable && addr < g_cp15.itcm_size)
        return Arm9CodeTiming::Itcm;
    if (!g_arm9_region_code_timing_valid) {
        g_arm9_region_code_timing = arm9_code_timing(addr);
        g_arm9_region_code_timing_valid = true;
    }
    return g_arm9_region_code_timing;
}

Arm9CodeTiming arm9_latch_code_timing(uint32_t addr) {
    g_arm9_region_code_timing = arm9_code_timing(addr);
    g_arm9_region_code_timing_valid = true;
    // Every taken branch lands here (arm9_refill_cycles), so republishing the
    // inline code-fetch class costs three stores per control transfer and
    // keeps the emitted fast path live across CP15 writes.
    arm9_code_fast_publish();
    if (g_cp15.itcm_enable && addr < g_cp15.itcm_size)
        return Arm9CodeTiming::Itcm;
    return g_arm9_region_code_timing;
}

// ARM9 GBA-slot timings are selected dynamically by EXMEMCNT.  melonDS feeds
// these through SetARM9RegionTimings(), including the ARM946E-S three-cycle
// non-sequential CPU penalty, and then shifts bus timings into the ARM9's 2x
// clock domain in ARMv5::UpdateRegionTimings().  Keep this separate from the
// generic uncached fallback: the slot's waitstate fields can change at runtime
// and the unselected CPU sees a fast 32-bit void region instead.
inline uint32_t arm9_gba_slot_cycles(uint32_t addr, uint32_t width,
                                     bool sequential) {
    const bool arm9_owns = (nds_exmemcnt(0) & 0x0080u) == 0u;
    if (!arm9_owns) {
        // SetARM9RegionTimings(..., region=void, buswidth=32, N=1, S=1).
        return arm9_bus_clocks(sequential && width >= 4u ? 2u : 8u);
    }

    static constexpr uint8_t n[4] = {10u, 8u, 6u, 18u};
    const uint16_t ex = nds_exmemcnt(0);
    if (addr < 0x0A000000u) {
        const uint32_t n16 = n[(ex >> 2u) & 3u];
        const uint32_t s16 = (ex & 0x0010u) ? 4u : 6u;
        if (sequential && width >= 4u)
            return (2u * s16) << NDS_ARM9_CLOCK_SHIFT;              // S32, then ARM9 x2
        const uint32_t nonseq = width >= 4u ? n16 + s16 : n16;
        return (nonseq + 3u) << NDS_ARM9_CLOCK_SHIFT;               // N32/N16 + CPU N, x2
    }

    // melonDS currently passes buswidth=8 to SetARM9RegionTimings(), whose
    // non-16-bit path models the SRAM window as a 32-bit bus: N32=N16 and
    // S32=S16.  Reproduce that effective model exactly.
    const uint32_t ram_n = n[ex & 3u];
    if (sequential && width >= 4u) return ram_n << NDS_ARM9_CLOCK_SHIFT;
    return (ram_n + 3u) << NDS_ARM9_CLOCK_SHIFT;
}

// Data-access memory timing (Commit C for the ARM9; Commit D for the ARM7).
// ARM9: returns the RAW region data cost (numD). The code/data overlap
// (melonDS: max(numC+numD-6, max(numC,numD))) is applied ONCE per
// instruction by arm9_cycle_combine, over the SUM of every call this
// instruction makes (e.g. one per register for LDM/STM) â€” never here, so
// this always returns the true per-access cost regardless of how many
// calls a single instruction makes or whether a given call is the
// sequential continuation of an LDM/STM. Cost is in the active CPU's
// cycle units (ARM9 = 2x system). Region costs are a first cut,
// calibrated against the oracle's cyc9-at-equal-retired-index.
//
// ARM7: region-aware per melonDS's ARM7MemTimings (single 8/16-bit accesses are
// always charged at the region's N â€” melonDS's DataRead8/16 always index the
// nonseq slot; only 32-bit LDM/STM continuations use `sequential` for S). For
// "fast" regions (BIOS/WRAM/IO) this reproduces melonDS's LDR/STR/LDM/STM cost
// EXACTLY against the recompiler's static ARMv4T base table (verified by hand:
// e.g. a fast-region LDR is base=2 + data=1 = 3, matching melonDS's
// AddCycles_CDI numC(1)+numD(1)+1 = 3). The one place the static base table
// ordinary instruction costs are additive. Taken branches instead use the
// target-region-dependent arm7_refill_cycles() at the actual transfer site,
// so no data-side calibration discount is needed.
//
// FAST PATH (beads-yjp.70 phase 2 B): this body is now the FALLBACK. The
// common cases — ARM9 ITCM / DTCM / D-cacheable / main RAM / palette+VRAM /
// generic uncached, ARM7 main RAM / VRAM / fast (BIOS,WRAM,IO,void) — are
// reproduced as a handful of inline instructions by runtime_mem_cycles() in
// recompiler/armv4t/nds_cycles.h, over the same TCM mirrors and the same
// page-granular CP15 cacheability bitmap. Anything that depends on live I/O
// register state (the GBA slot's EXMEMCNT waitstates, the Wi-Fi region's
// WIFIWAITCNT), and anything at all while the mem-timing profile build is
// selected, still lands here. Both spellings are ONE model: any change to
// this function must be made in the inline path too, and
// runner/tests/mem_timing_test.cpp sweeps every region boundary to prove
// they agree bit-for-bit.
extern "C" uint32_t runtime_mem_cycles_slow(uint32_t addr, uint32_t width,
                                            uint32_t sequential) {
    g_last_data_addr[g_nds_active == NDS_ARM9 ? 0 : 1] = addr;
    if (g_nds_active != NDS_ARM9) {
        Arm7Region r = arm7_region(addr);
        uint32_t n32 = arm7_n32(r);
        uint32_t s32 = arm7_s32(r);
        // melonDS: single 8/16-bit transfers always cost N (DataRead8/16);
        // only 32-bit transfers (LDR/STR/LDM/STM) see the sequential S rate.
        const uint32_t data =
            (width >= 4u) ? (sequential ? s32 : n32) : r.n16;
#if defined(NDS_PROFILE_MEM_TIMING)
        mem_timing_note(1u, width, sequential,
                        arm7_mem_timing_region(addr), data);
#endif
        return data;
    }
    uint32_t data;
#if defined(NDS_PROFILE_MEM_TIMING)
    MemTimingRegion region = MemTimingRegion::Arm9Other;
#endif
    if (g_cp15.itcm_enable && addr < g_cp15.itcm_size) {
        data = 1u;                                          // ITCM
#if defined(NDS_PROFILE_MEM_TIMING)
        region = MemTimingRegion::Arm9Itcm;
#endif
    } else if (g_cp15.dtcm_enable && addr >= g_cp15.dtcm_base &&
               addr - g_cp15.dtcm_base < g_cp15.dtcm_size) {
        data = 1u;                                          // DTCM
#if defined(NDS_PROFILE_MEM_TIMING)
        region = MemTimingRegion::Arm9Dtcm;
#endif
    } else if (cp15_data_cacheable(addr)) {
        data = sequential ? 1u : 3u;                        // averaged D-cache
#if defined(NDS_PROFILE_MEM_TIMING)
        region = MemTimingRegion::Arm9Dcache;
#endif
    } else if (addr >= 0x08000000u && addr < 0x0B000000u) {
        data = arm9_gba_slot_cycles(addr, width, sequential != 0u);
#if defined(NDS_PROFILE_MEM_TIMING)
        region = addr < 0x0A000000u
            ? MemTimingRegion::Arm9GbaRom
            : MemTimingRegion::Arm9GbaSram;
#endif
    } else {
        const bool main_ram = addr >= 0x02000000u && addr < 0x03000000u;
        const bool pal_vram = addr >= 0x05000000u && addr < 0x07000000u;
#if defined(NDS_PROFILE_MEM_TIMING)
        region = main_ram
            ? MemTimingRegion::Arm9MainRam
            : pal_vram ? MemTimingRegion::Arm9PalVram
                       : MemTimingRegion::Arm9Other;
#endif
        if (sequential)
            data = (main_ram || pal_vram) ? 4u : 2u;
        else if (width >= 4u)
            data = main_ram ? 18u : (pal_vram ? 10u : 8u);
        else
            data = main_ram ? 16u : 8u;
        data = arm9_bus_clocks(data);
    }
#if defined(NDS_PROFILE_MEM_TIMING)
    mem_timing_note(0u, width, sequential, region, data);
#endif
    return data;                // raw numD in ARM9 clock units
}

// The ORIGINAL runtime_mem_cycles body, retained verbatim (minus the
// profile-counter hooks) as the equivalence oracle for
// runner/tests/mem_timing_test.cpp: it resolves cacheability through the
// per-access MPU region WALK rather than the page bitmap, and it never
// consults the inline fast path's published mirrors, so a bug in either
// derived structure shows up as a mismatch.
extern "C" uint32_t runtime_mem_cycles_reference(uint32_t addr, uint32_t width,
                                                uint32_t sequential) {
    if (g_nds_active != NDS_ARM9) {
        Arm7Region r = arm7_region(addr);
        uint32_t n32 = arm7_n32(r);
        uint32_t s32 = arm7_s32(r);
        return (width >= 4u) ? (sequential ? s32 : n32) : r.n16;
    }
    if (g_cp15.itcm_enable && addr < g_cp15.itcm_size) return 1u;
    if (g_cp15.dtcm_enable && addr >= g_cp15.dtcm_base &&
        addr - g_cp15.dtcm_base < g_cp15.dtcm_size)
        return 1u;
    if (cp15_data_cacheable_reference(addr)) return sequential ? 1u : 3u;
    if (addr >= 0x08000000u && addr < 0x0B000000u)
        return arm9_gba_slot_cycles(addr, width, sequential != 0u);
    const bool main_ram = addr >= 0x02000000u && addr < 0x03000000u;
    const bool pal_vram = addr >= 0x05000000u && addr < 0x07000000u;
    if (sequential) return arm9_bus_clocks((main_ram || pal_vram) ? 4u : 2u);
    if (width >= 4u) return arm9_bus_clocks(main_ram ? 18u : (pal_vram ? 10u : 8u));
    return arm9_bus_clocks(main_ram ? 16u : 8u);
}

#if defined(NDS_PROFILE_MEM_TIMING)
std::string nds_mem_timing_profile_json() {
    const bool enabled = mem_timing_count_enabled();
    std::string out = std::string("{\"enabled\":") +
        (enabled ? "true" : "false") +
        ",\"mode\":\"" + (enabled ? "count" : "off") +
        "\",\"cells\":[";
    bool first = true;
    uint64_t total_calls = 0u;
    uint64_t total_guest_cycles = 0u;
    for (size_t cpu = 0; cpu < kMemTimingCpuCount; ++cpu) {
        for (size_t width = 0; width < kMemTimingWidthCount; ++width) {
            for (size_t sequential = 0;
                 sequential < kMemTimingSequentialCount; ++sequential) {
                for (size_t region = 0; region < kMemTimingRegionCount;
                     ++region) {
                    const MemTimingStats& stats =
                        g_mem_timing_cells[cpu][width][sequential][region];
                    if (stats.calls == 0u) continue;
                    total_calls += stats.calls;
                    total_guest_cycles += stats.guest_cycles;
                    if (!first) out.push_back(',');
                    first = false;
                    out += "{\"cpu\":" + std::to_string(cpu ? 7 : 9) +
                           ",\"width\":\"" + mem_timing_width_name(width) +
                           "\",\"sequential\":\"" +
                           mem_timing_sequential_name(sequential) +
                           "\",\"region\":\"" +
                           mem_timing_region_name(
                               static_cast<MemTimingRegion>(region)) +
                           "\",\"calls\":" + std::to_string(stats.calls) +
                           ",\"guest_cycles\":" +
                           std::to_string(stats.guest_cycles) +
                           ",\"min_cycles\":" +
                           std::to_string(stats.min_cycles) +
                           ",\"max_cycles\":" +
                           std::to_string(stats.max_cycles) + "}";
                }
            }
        }
    }
    out += "],\"total_calls\":" + std::to_string(total_calls) +
           ",\"total_guest_cycles\":" +
           std::to_string(total_guest_cycles) + "}";
    return out;
}
#endif

// Code-FETCH memory timing (Commit B for the ARM9 â€” see docs/scheduler_design.md
// â€” Commit D for the ARM7). Charged per retired instruction on the active CPU,
// on TOP of the static per-instruction base baked into the recompiler's ARMv4T
// cost table (external/arm-recomp-core/common/arm_ir.cpp instr_cycle_base), which already
// assumes a 1-cycle sequential code fetch ("1S") for every op.
//
// ARM9: returns the RAW numC (this instruction's own code-fetch cost, or a
// branch/PC-write TARGET's, when called from arm_codegen.cpp's pipeline-
// refill term) â€” melonDS: all code accesses are forced nonseq 32-bit
// (ARM.h:254), so numC is the region's N32 cost (post +3 ARM9 nonseq
// penalty on every region except main RAM, post x2 ARM9 clock shift), e.g.
// uncached BIOS fetch = 8 ARM9 cyc. arm9_cycle_combine (bottom of this
// file) is the ONLY place that folds numC together with numD/numI per
// melonDS's exact AddCycles_C/CI/CD/CDI â€” this function must never predict
// or absorb any part of that combine itself. Constants are a first cut,
// calibrated against the oracle's cyc9-at-equal-retired-index.
//
// ARM7: the static base's baked-in "1S" already matches melonDS's steady-state
// AddCycles_C exactly for every region that is genuinely 1-cycle-sequential â€”
// which is every ARM7 region EXCEPT main RAM / VRAM in ARM (32-bit) mode, where
// the 16-bit bus splits S32=S16+S16=2. So the ONLY correction needed here is
// that one region/width case (+1); everywhere else this returns 0 â€” adding a
// naive flat code-fetch cost on top of the ARM7's already-fast base would only
// overcharge further (measured starting point: native ~1.85 cyc/insn vs oracle
// ~1.63, i.e. ALREADY over, not under). Taken branches bypass this current-PC
// correction and charge the target region through arm7_refill_cycles().
extern "C" uint32_t runtime_code_cycles(uint32_t pc) {
    if (g_nds_active != NDS_ARM9) {
        g_last_code_pc[1] = pc;
        Arm7Region r = arm7_region(pc);
        if (r.bus_width == 32u) return 0u;                  // 32-bit-bus region: S32=S16=1
        const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0u;
        if (thumb) return 0u;                               // S16=1, matches the baked "1S"
        uint32_t s32 = r.s16 + r.s16;
        return (s32 > 1u) ? (s32 - 1u) : 0u;                 // ARM-mode S32 beyond the baked 1
    }
    // ARM9 code fetch is FORCED non-sequential 32-bit â€” melonDS: "all code
    // accesses are forced nonseq 32bit" (ARM.h:254); there is NO sequential-fetch
    // speedup on the ARM9 (RegionCodeCycles is pinned to the region's N32 cost).
    // Charge that N32 cost (post +3 non-seq penalty on every region except main
    // RAM, post x2 ARM9 clock shift) on EVERY fetch â€” the full RAW numC; the
    // combine (arm9_cycle_combine) is what folds this together with numD/numI,
    // not this function.
    // (Per-PU-region cacheability -> flat averaged 3/1 is a later refinement; the
    // firmware MPU/cache isn't set up yet during the early-boot IPC handshake.)
    g_last_code_pc[0] = pc;
    // Thumb "free second half" (melonDS numC=(R15&2)?0:CodeCycles): the ARM9
    // fetches 32 bits even in Thumb, so the odd-halfword instruction shares its
    // predecessor's fetch and costs ZERO. Halves the cost of Thumb loops (e.g.
    // the firmware's Thumb BIOS IRQ-wait spin during the IPC handshake). This is
    // a true raw-zero (not a baseline absorption) â€” kept as-is.
    const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0u;
    // NOTE: this early return must stay AHEAD of arm9_current_code_timing —
    // that call latches the region class as a side effect when nothing has
    // been latched yet, and the odd-halfword fetch must not do that.
    if (thumb && (pc & 2u)) return 0u;
    const Arm9CodeTiming timing = arm9_current_code_timing(pc);
    // Republish for the emitted inline path (nds_code_numc): reaching this
    // function from a bank means the publication was stale (a CP15 write bumped
    // g_cp15_timing_generation, or nothing had been latched yet), and
    // arm9_current_code_timing above has just re-established the latch. An
    // odd-halfword Thumb fetch returns above without publishing; the next
    // even-halfword instruction publishes for it.
    arm9_code_fast_publish();
    if (timing == Arm9CodeTiming::Itcm) return 1u;   // ITCM
    // I-cache-served region: melonDS degrades the fetch to a flat averaged cost
    // (kCodeCacheTiming=3 at a 32-byte line boundary, else 1; un-shifted). This
    // is what makes the firmware's BIOS spin loop cheap during the IPC handshake.
    if (timing == Arm9CodeTiming::Cached) {
        // Execute prefetches ahead of the instruction being retired.  The
        // CodeCycles consumed by this instruction were set by CodeRead32 at
        // current+4 in Thumb or current+8 in ARM state; cache-line timing is
        // keyed to that fetch address, not the architectural instruction PC.
        const uint32_t fetch_addr = pc + (thumb ? 4u : 8u);
        return (fetch_addr & 0x1Fu) ? 1u : 3u;
    }
    if (timing == Arm9CodeTiming::MainRam) return arm9_bus_clocks(18u);  // main RAM N32=(8+1), x2
    return arm9_bus_clocks(8u);                                                    // WRAM/IO/OAM 32-bit: (1+3)x2
}

// ARM7 pipeline refill for a control transfer. `target` carries the
// destination instruction-set state in bit 0. JumpTo fetches N+S from the
// target region; ARM-mode fetches split on the 16-bit main-RAM/VRAM bus.
extern "C" uint32_t arm7_refill_cycles(uint32_t target) {
    const bool thumb = (target & 1u) != 0u;
    const Arm7Region r = arm7_region(target & ~1u);
    if (thumb) return r.n16 + r.s16;
    const uint32_t n32 = arm7_n32(r);
    const uint32_t s32 = arm7_s32(r);
    return n32 + s32;
}

// ARM9 pipeline refill cost for a control transfer. `target` carries the
// destination instruction-set state in bit 0 (set = Thumb), so this helper is
// independent of the caller's still-current CPSR.T. melonDS ARMv5::JumpTo
// fetches one 32-bit word for an even-half Thumb target and two words for ARM
// or an odd-half Thumb target.
extern "C" uint32_t arm9_refill_cycles(uint32_t target) {
    const bool thumb = (target & 1u) != 0u;
    const uint32_t addr = target & ~1u;
    const uint32_t words = (thumb && !(addr & 2u)) ? 1u : 2u;
    // JumpTo snapshots the target region's current timing before fetching the
    // replacement pipeline. Subsequent straight-line fetches retain it even if
    // CP15 changes the underlying memory-timing map.
    const Arm9CodeTiming timing = arm9_latch_code_timing(addr);
    if (timing == Arm9CodeTiming::Itcm)
        return words;
    if (timing == Arm9CodeTiming::Cached) {
        uint32_t cycles = 3u;                              // branch fetch
        if (words == 2u) {
            const uint32_t second = addr + (thumb ? 2u : 4u);
            cycles += (second & 0x1Fu) ? 1u : 3u;
        }
        return cycles;
    }
    const uint32_t cc = arm9_bus_clocks(timing == Arm9CodeTiming::MainRam ? 18u : 8u);
    return words * cc;
}

// ARM7 memory instructions use melonDS ARMv4::AddCycles_CD/CDI.  The old
// flat `base + numD` expression is exact on fast same-bus regions, but it
// overcounts accesses between BIOS/WRAM code and the 16-bit main-RAM bus
// because those buses overlap.  Reconstruct the raw non-sequential code cost
// and apply the source model once over the instruction's accumulated numD.
extern "C" uint32_t arm7_cycle_combine(uint32_t flat_cycles, uint32_t numD,
                                        uint32_t is_load,
                                        uint32_t has_internal) {
    // Zero-cost resync tick: codegen zeroes every accumulator before a
    // BL/fall-through dispatch and re-ticks after the callee returns purely
    // as an IRQ-delivery boundary. A real instruction always carries the
    // baked 1S in flat_cycles, so flat==0 with no data identifies that
    // resync â€” it must not inherit the seqC-1 fetch correction below (which
    // charged a spurious +1 for ARM-mode code on the 16-bit main-RAM bus,
    // e.g. the SM64DS ARM7 runtime-RAM bank; arm9_cycle_combine's all-zero
    // case already returns 0).
    if (flat_cycles == 0u && numD == 0u) return 0u;
    if (numD == 0u) {
        // The portable flat cost contains one baked sequential code cycle.
        // Replace that single cycle with melonDS's real S fetch for C-class
        // instructions, or its N fetch for CI-class instructions. CD/CDI
        // below already return the complete code+data cost and must not
        // receive a second correction from the retire observer.
        const uint32_t pc = g_last_code_pc[1];
        const Arm7Region code = arm7_region(pc);
        const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0u;
        const uint32_t seqC = thumb ? code.s16 : arm7_s32(code);
        if (!has_internal) return flat_cycles + seqC - 1u;
        const uint32_t nonseqC = thumb ? code.n16 : arm7_n32(code);
        return flat_cycles + nonseqC - 1u;
    }

    const uint32_t pc = g_last_code_pc[1];
    const uint32_t data_addr = g_last_data_addr[1];
    const Arm7Region code = arm7_region(pc);
    const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0u;
    uint32_t numC = thumb ? code.n16 : arm7_n32(code);
    const bool code_main = pc >= 0x02000000u && pc < 0x03000000u;
    const bool data_main = data_addr >= 0x02000000u && data_addr < 0x03000000u;

    if (data_main) {
        if (code_main) return numC + numD;
        if (is_load) ++numC;
        const uint32_t overlap = (numC + numD > 3u) ? numC + numD - 3u : 0u;
        return std::max(overlap, std::max(numC, numD));
    }
    if (code_main) {
        if (is_load) ++numD;
        const uint32_t overlap = (numC + numD > 3u) ? numC + numD - 3u : 0u;
        return std::max(overlap, std::max(numC, numD));
    }
    return numC + numD + (is_load ? 1u : 0u);
}
