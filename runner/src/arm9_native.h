#pragma once
#include <cstdint>
#include <string>

struct NdsNativeCounters {
    uint64_t compiled=0,clears=0,ranges=0,entries=0,floors=0,compile_ns=0;
    uint64_t sampled_run_ns=0,run_samples=0;
    NdsNativeCounters& operator+=(const NdsNativeCounters& b) {
        compiled+=b.compiled;clears+=b.clears;ranges+=b.ranges;entries+=b.entries;floors+=b.floors;compile_ns+=b.compile_ns;
        sampled_run_ns+=b.sampled_run_ns;run_samples+=b.run_samples;return *this;
    }
    NdsNativeCounters operator-(const NdsNativeCounters& b) const {
        const auto delta=[](uint64_t a,uint64_t previous){return a>=previous?a-previous:a;};
        return {delta(compiled,b.compiled),delta(clears,b.clears),delta(ranges,b.ranges),delta(entries,b.entries),delta(floors,b.floors),delta(compile_ns,b.compile_ns),delta(sampled_run_ns,b.sampled_run_ns),delta(run_samples,b.run_samples)};
    }
};
void nds_arm9_native_counters(NdsNativeCounters (&out)[2]);

// Optional execution machinery. The faithful runner remains the portable host
// implementation and owns device behavior, exceptions and unsupported opcodes.
bool nds_arm9_native_run();
// The ARM9 is in a loop that only reads a display or geometry status register
// and branches back, and has the state it had one turn ago. Nothing changes for
// it until the next event, so the caller may go straight there.
bool nds_arm9_native_polling();
bool nds_arm9_native_supported();
bool nds_arm9_observation_service();
void nds_arm9_native_note_write();
void nds_arm9_native_note_write_pages(const uint32_t* first, uint32_t count);
void nds_arm9_native_flush_writes();
// A page joined the protected set (guest_pages.h): drop it from the published
// store tables of both CPUs. The set itself belongs to the engine.
void nds_arm9_native_protect_page(const uint32_t* cell);
void nds_arm9_native_clear();
// Release obsolete guest ARM7 translation/watch state after native takeover.
void nds_arm7_native_release();
void nds_arm9_native_census(bool enabled, bool reset);
std::string nds_arm9_native_json();
std::string nds_arm9_native_invalidations_json();
// Explicit diagnostic export of the bounded, default-off compilation census.
// Kept separate so ordinary per-frame status does not serialize code locations.
std::string nds_arm9_native_compilation_json(bool reset=false);
void nds_arm9_native_prepare_initialize(const std::string& rom_sha1);
// Host-only work at a paused CPU boundary; never advances guest time/state.
bool nds_arm9_native_prepare_idle(uint32_t budget_us);
std::string nds_arm9_native_preparation_json();
