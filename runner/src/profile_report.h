// profile_report.h — shared NDS_PROFILE_GPU / NDS_PROFILE_SCHED report.
//
// One printer for every exit path (batch, interactive soak) so a profiled
// run always yields its numbers regardless of run mode. Prints nothing when
// no samples were collected (profiling env vars absent).

#pragma once

#include <cstdio>
#include <cstdint>

// Host-session accounting, deliberately outside reset/save/rollback state.
// One unit is an ARM instruction or a Thumb halfword committed to execute,
// including condition-failed instructions, matching generated-bank prologues.
class NdsInstructionCountScope {
public:
    explicit NdsInstructionCountScope(int cpu);
    ~NdsInstructionCountScope();
    NdsInstructionCountScope(const NdsInstructionCountScope&) = delete;
    NdsInstructionCountScope& operator=(const NdsInstructionCountScope&) = delete;
private:
    int cpu_;
    uint64_t total_, interpreted_, jit_, pairs_, functions_, function_floor_;
};
// Actual Dynarmic retirement ticks, excluding its deferred interpreter/service
// handoff. Thumb long-branch pairs add the second executed halfword separately.
void nds_instruction_share_note_jit(int cpu, uint64_t instructions);
void nds_instruction_share_note_thumb_pairs(int cpu, uint32_t pairs);
// What function_provider.h ran since it last said so: in generated functions, and
// in the interpreter between them. A Thumb long-branch pair counts once here.
void nds_instruction_share_note_functions(int cpu, uint64_t functions, uint64_t interpreted);
void nds_instruction_share_report();

void nds_profile_report(std::FILE* out);
