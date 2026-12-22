#include "platform_extension.h"

#include <cstdio>

#include "scheduler.h"
#include "state.h"

extern "C" void nds_halt(const char* reason);

namespace {
std::string stopped;
bool restarting = false;
}

void nds_platform_start_arm9(uint32_t entry, uint32_t sp, uint32_t cpsr) {
    scheduler_set_cpu_boot(0, entry, sp, 0, 0);
    scheduler_set_cpu_registers(0, entry, sp, cpsr);
}

void nds_platform_stop(const std::string& name) {
    if (!stopped.empty()) return;  // the first stop is the finding
    char where[160];
    std::snprintf(where, sizeof(where), " (ARM%c pc=%08X lr=%08X r0=%08X r1=%08X r2=%08X time=%llu)",
                  g_nds_active == NDS_ARM9 ? '9' : '7', g_cpu.R[15], g_cpu.R[14], g_cpu.R[0],
                  g_cpu.R[1], g_cpu.R[2], static_cast<unsigned long long>(scheduler_system_timestamp()));
    stopped = name + where;
    std::fprintf(stderr, "[platform] stopped: %s\n", stopped.c_str());
    nds_halt(stopped.c_str());
}

void nds_platform_restart(const char* reason) {
    std::fprintf(stderr, "[platform] title restarts: %s\n", reason);
    restarting = true;
}
bool nds_platform_restarting() { return restarting; }
void nds_platform_restarted() { restarting = false; }

const char* nds_platform_stopped() { return stopped.empty() ? nullptr : stopped.c_str(); }

bool nds_platform_swi(uint32_t number) {
    return g_nds_active == NDS_ARM9 && nds_platform_extension().swi(number);
}

void nds_platform_access(uint32_t address, uint32_t width, bool write, const char* what) {
    char text[96];
    std::snprintf(text, sizeof(text), "%s %08X, %s of %u bytes", what, address, write ? "write" : "read", width);
    nds_platform_stop(text);
}
