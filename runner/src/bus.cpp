// bus.cpp â€” DS memory bus (first bring-up slice: ARM9-centric).
//
// Implements bus_read/write_{u8,u16,u32} (the C ABI the recompiled banks
// call) over the DS memory map. Per-CPU views branch on g_nds_active.
// ARM9 honors CP15-placed ITCM (at 0) and DTCM (at a configurable base),
// which is why g_cp15 is consulted here.
//
// Memory map per GBATEK ("DS Memory Map"). I/O registers are stubbed for
// now (return 0, logged) â€” they get real models as the boot demands them
// (IPC, SPI, IRQ, POWCNTâ€¦). An always-on access ring records every bus
// touch so a probe can query the window of interest retroactively
// (OBSERVABILITY rule â€” never arm-then-capture).

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "state.h"
#include "build_policy.h"
#include "guest_pages.h"
#if defined(NDS_ARM9_DYNARMIC)
#include "arm9_native.h"
#endif
#include "savestate.h"
#include "main_ram_geometry.h"
#include "runtime_arm.h"
#include "io.h"
#include "mem_timing_profile.h"
#include "pc_profile.h"
#include "wifi.h"
#include "vram.h"
#include "emu_profile.h"
#if defined(NDS_PLATFORM_EXTENSION)
#include "platform_extension.h"
#endif
#if defined(NDS_OFFLINE_ARM7)
#include "offline_arm7.h"
#include "offline_arm7_sound.h"
#include "spu.h"
#endif

namespace {

#if defined(NDS_PROFILE_MEM_TIMING)
enum class MemTimingRegion : uint8_t {
    Arm9Itcm,
    Arm9Dtcm,
    Arm9Dcache,
    Arm9GbaRom,
    Arm9GbaSram,
    Arm9MainRam,
    Arm9PalVram,
    Arm9Other,
    Arm7MainRam,
    Arm7Vram,
    Arm7Wifi,
    Arm7GbaRom,
    Arm7GbaSram,
    Arm7OtherFast,
    Count,
};

constexpr size_t kMemTimingCpuCount = 2u;
constexpr size_t kMemTimingWidthCount = 4u;
constexpr size_t kMemTimingSequentialCount = 3u;
constexpr size_t kMemTimingRegionCount =
    static_cast<size_t>(MemTimingRegion::Count);

struct MemTimingStats {
    uint64_t calls = 0u;
    uint64_t guest_cycles = 0u;
    uint32_t min_cycles = UINT32_MAX;
    uint32_t max_cycles = 0u;
};

using MemTimingCells = std::array<std::array<std::array<std::array<
    MemTimingStats, kMemTimingRegionCount>, kMemTimingSequentialCount>,
    kMemTimingWidthCount>, kMemTimingCpuCount>;
MemTimingCells g_mem_timing_cells{};

bool mem_timing_count_enabled() {
    static const bool enabled = [] {
        const char* mode = std::getenv("NDS_MEM_TIMING_PROFILE");
        if (!mode || !*mode || std::strcmp(mode, "off") == 0) return false;
        if (std::strcmp(mode, "count") == 0) return true;
        std::fprintf(stderr,
            "invalid NDS_MEM_TIMING_PROFILE (expected off/count); disabling\n");
        return false;
    }();
    return enabled;
}

size_t mem_timing_width_index(uint32_t width) {
    return width == 1u ? 0u : width == 2u ? 1u : width == 4u ? 2u : 3u;
}

size_t mem_timing_sequential_index(uint32_t sequential) {
    return sequential == 0u ? 0u : sequential == 1u ? 1u : 2u;
}

const char* mem_timing_width_name(size_t index) {
    static constexpr const char* names[] = {"1", "2", "4", "other"};
    return names[index];
}

const char* mem_timing_sequential_name(size_t index) {
    static constexpr const char* names[] = {"0", "1", "other"};
    return names[index];
}

const char* mem_timing_region_name(MemTimingRegion region) {
    static constexpr const char* names[] = {
        "arm9_itcm", "arm9_dtcm", "arm9_dcache", "arm9_gba_rom",
        "arm9_gba_sram", "arm9_main_ram", "arm9_pal_vram",
        "arm9_other", "arm7_main_ram", "arm7_vram", "arm7_wifi",
        "arm7_gba_rom", "arm7_gba_sram", "arm7_other_fast",
    };
    return names[static_cast<size_t>(region)];
}

void mem_timing_note(uint32_t cpu, uint32_t width, uint32_t sequential,
                     MemTimingRegion region, uint32_t guest_cycles) {
    if (!mem_timing_count_enabled()) return;
    MemTimingStats& stats =
        g_mem_timing_cells[cpu][mem_timing_width_index(width)]
                          [mem_timing_sequential_index(sequential)]
                          [static_cast<size_t>(region)];
    ++stats.calls;
    stats.guest_cycles += guest_cycles;
    stats.min_cycles = std::min(stats.min_cycles, guest_cycles);
    stats.max_cycles = std::max(stats.max_cycles, guest_cycles);
}

MemTimingRegion arm7_mem_timing_region(uint32_t addr) {
    if (addr >= 0x02000000u && addr < 0x03000000u)
        return MemTimingRegion::Arm7MainRam;
    if (addr >= 0x06000000u && addr < 0x07000000u)
        return MemTimingRegion::Arm7Vram;
    if (addr >= 0x04800000u && addr < 0x04810000u)
        return MemTimingRegion::Arm7Wifi;
    if (addr >= 0x08000000u && addr < 0x0A000000u)
        return MemTimingRegion::Arm7GbaRom;
    if (addr >= 0x0A000000u && addr < 0x0B000000u)
        return MemTimingRegion::Arm7GbaSram;
    return MemTimingRegion::Arm7OtherFast;
}
#endif

// Backing stores. Sized to the architectural maxima; mirroring is applied
// at access time.
std::vector<uint8_t> g_main_ram;     // shared main-memory backing
std::vector<uint8_t> g_itcm;         // 32 KB max (ARM9)
std::vector<uint8_t> g_dtcm;         // 16 KB max (ARM9)
std::vector<uint8_t> g_shared_wram;  // 32 KB shared WRAM
std::vector<uint8_t> g_arm7_wram;    // 64 KB ARM7-only WRAM
std::vector<uint8_t> g_arm9_bios;    // 4 KB
std::vector<uint8_t> g_arm7_bios;    // 16 KB

// Tier-3 is permitted only for guest-materialized code. Track writes by
// physical backing page so mirrored virtual addresses and the two CPU views
// share one provenance generation. Reset/host image initialization does not
// mark pages; CPU stores and hardware masters converge on bus_write_* below.
constexpr uint32_t kExecPageShift = 12u;
constexpr uint32_t kExecPageSize = 1u << kExecPageShift;
std::vector<uint32_t> g_main_ram_generation;
std::vector<uint32_t> g_itcm_generation;
std::vector<uint32_t> g_dtcm_generation;
std::vector<uint32_t> g_shared_wram_generation;
std::vector<uint32_t> g_arm7_wram_generation;
std::vector<uint8_t> g_main_ram_written;
std::vector<uint8_t> g_itcm_written;
std::vector<uint8_t> g_dtcm_written;
std::vector<uint8_t> g_shared_wram_written;
std::vector<uint8_t> g_arm7_wram_written;

#if defined(NDS_BANKED_WRAM)
// Movable work RAM: NDS_BANKED_WRAM blocks of 32 KiB, placed per CPU and per
// 32 KiB window of 0x03000000..0x03FFFFFF; -1 leaves the DS mapping in place.
constexpr uint32_t kBankBytes = 0x8000u, kBankWindows = 512u;
std::vector<uint8_t> g_bank_ram, g_bank_ram_written;
std::vector<uint32_t> g_bank_ram_generation;
int16_t g_bank_map[2][kBankWindows];
#endif
// The BIOS images are not guest-writable and take no part in the provenance
// above. Their cells only name the pages for guest_pages.h.
std::vector<uint32_t> g_arm9_bios_generation;
std::vector<uint32_t> g_arm7_bios_generation;

const std::vector<uint32_t>* const kPhysicalPages[] = {
    &g_main_ram_generation, &g_shared_wram_generation, &g_arm7_wram_generation,
    &g_itcm_generation, &g_dtcm_generation,
#if defined(NDS_BANKED_WRAM)
    &g_bank_ram_generation,
#endif
    &g_arm9_bios_generation, &g_arm7_bios_generation,
};

std::vector<uint32_t>* generation_for_ptr(const uint8_t* ptr,
                                          uint32_t* offset) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    auto match = [&](const std::vector<uint8_t>& bytes,
                     std::vector<uint32_t>& generations) -> bool {
        const uintptr_t base = reinterpret_cast<uintptr_t>(bytes.data());
        if (p < base || p >= base + bytes.size()) return false;
        *offset = static_cast<uint32_t>(p - base);
        return true;
    };
    if (match(g_main_ram, g_main_ram_generation)) return &g_main_ram_generation;
    if (match(g_itcm, g_itcm_generation)) return &g_itcm_generation;
    if (match(g_dtcm, g_dtcm_generation)) return &g_dtcm_generation;
    if (match(g_shared_wram, g_shared_wram_generation)) return &g_shared_wram_generation;
    if (match(g_arm7_wram, g_arm7_wram_generation)) return &g_arm7_wram_generation;
#if defined(NDS_BANKED_WRAM)
    if (match(g_bank_ram, g_bank_ram_generation)) return &g_bank_ram_generation;
#endif
    return nullptr;
}

std::vector<uint8_t>* written_for_ptr(const uint8_t* ptr, uint32_t* offset);

void note_ram_write(uint8_t* ptr, uint32_t width) {
    uint32_t offset = 0;
    std::vector<uint32_t>* generations = generation_for_ptr(ptr, &offset);
    if (!generations || width == 0u) return;
    const uint32_t first = offset >> kExecPageShift;
    const uint32_t last = (offset + width - 1u) >> kExecPageShift;
    for (uint32_t page = first; page <= last && page < generations->size(); ++page) {
        uint32_t& generation = (*generations)[page];
        if (++generation == 0u) generation = 1u;
    }
    runtime_note_code_write_pages(generations->data() + first,
        std::min<uint32_t>(last + 1u, generations->size()) - first);
    uint32_t written_offset = 0u;
    if (std::vector<uint8_t>* written =
            written_for_ptr(ptr, &written_offset)) {
        const uint32_t end = std::min<uint32_t>(
            static_cast<uint32_t>(written->size()), written_offset + width);
        std::fill(written->begin() + written_offset,
                  written->begin() + end, uint8_t{1});
    }
}

uint32_t page_generation_for_ptr(const uint8_t* ptr) {
    uint32_t offset = 0;
    std::vector<uint32_t>* generations = generation_for_ptr(ptr, &offset);
    if (!generations) return 0u;
    const uint32_t page = offset >> kExecPageShift;
    return page < generations->size() ? (*generations)[page] : 0u;
}

std::vector<uint8_t>* written_for_ptr(const uint8_t* ptr, uint32_t* offset) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    auto match = [&](const std::vector<uint8_t>& bytes,
                     std::vector<uint8_t>& written) -> bool {
        const uintptr_t base = reinterpret_cast<uintptr_t>(bytes.data());
        if (p < base || p >= base + bytes.size()) return false;
        *offset = static_cast<uint32_t>(p - base);
        return true;
    };
    if (match(g_main_ram, g_main_ram_written)) return &g_main_ram_written;
    if (match(g_itcm, g_itcm_written)) return &g_itcm_written;
    if (match(g_dtcm, g_dtcm_written)) return &g_dtcm_written;
    if (match(g_shared_wram, g_shared_wram_written)) return &g_shared_wram_written;
    if (match(g_arm7_wram, g_arm7_wram_written)) return &g_arm7_wram_written;
#if defined(NDS_BANKED_WRAM)
    if (match(g_bank_ram, g_bank_ram_written)) return &g_bank_ram_written;
#endif
    return nullptr;
}

// Always-on bus-access ring.
struct BusEvent {
    uint64_t seq;
    uint8_t  cpu;     // 0 ARM9 / 1 ARM7
    uint8_t  write;   // 0 read / 1 write
    uint8_t  width;   // 1 / 2 / 4
    uint32_t addr;
    uint32_t value;
};
constexpr uint32_t kRingSize = 8192;
BusEvent g_ring[kRingSize];
uint32_t g_ring_w = 0;
uint64_t g_ring_seq = 0;

constexpr uint32_t kWatchSize = 512;
BusWatchEvent g_watch[kWatchSize];
uint32_t g_watch_w = 0;
uint32_t g_watch_count = 0;

bool watch_range(uint32_t addr, uint32_t width, uint32_t lo, uint32_t hi) {
    uint32_t end = addr + width;
    return addr < hi && end > lo;
}

bool watch_addr(uint32_t addr, uint32_t width) {
    return watch_range(addr, width, 0x021F0000u, 0x021F0040u) ||
           // Firmware menu/settings job-control block. IPC callbacks and
           // editor state machines exchange command state here.
           watch_range(addr, width, 0x02356000u, 0x02356200u) ||
           watch_range(addr, width, 0x027FF800u, 0x027FF880u) ||
           // ARM9 firmware IRQ/callback stack.  Keeping this always-on makes
           // an interrupt accepted at the wrong instruction observable even
           // when the handler later reconverges in every architectural reg.
           watch_range(addr, width, 0x03003F00u, 0x03004000u) ||
           watch_range(addr, width, 0x0380F800u, 0x0380F840u) ||
           watch_range(addr, width, 0x04000130u, 0x04000138u) ||
           // Firmware settings performs a Wi-Fi MAC/RF self-test. Preserve
           // its complete MMIO tail so a wrong read can be traced to the
           // guest write that established the register value.
           watch_range(addr, width, 0x04800000u, 0x04810000u);
}

bool gba_slot_selected() {
    const bool arm7_owns = (nds_exmemcnt(0) & 0x0080u) != 0u;
    return (g_nds_active == NDS_ARM7) == arm7_owns;
}

uint16_t gba_open_bus_rom16(uint32_t addr) {
    static constexpr uint16_t decay[4] = {0xFE08u, 0x0000u, 0x0000u, 0xFFFFu};
    const int owner = (nds_exmemcnt(0) & 0x0080u) ? 1 : 0;
    const uint16_t ex = nds_exmemcnt(owner);
    return static_cast<uint16_t>(((addr >> 1u) & 0xFFFFu) |
                                 decay[(ex >> 2u) & 3u]);
}

bool gba_slot_read(uint32_t addr, uint32_t width, uint32_t* value) {
    if (addr < 0x08000000u || addr >= 0x0B000000u) return false;
    if (!gba_slot_selected()) {
        *value = 0u;
        return true;
    }
    if (addr < 0x0A000000u) {
        const uint32_t a = addr & ~1u;
        const uint16_t lo = gba_open_bus_rom16(a);
        if (width == 1u) *value = (lo >> ((addr & 1u) * 8u)) & 0xFFu;
        else if (width == 2u) *value = lo;
        else *value = uint32_t{lo} |
                      (uint32_t{gba_open_bus_rom16((addr & ~3u) + 2u)} << 16u);
    } else {
        // No GBA cartridge is inserted during firmware-menu boot.  melonDS's
        // empty-slot SRAM reads are pulled high.
        *value = width == 1u ? 0xFFu : width == 2u ? 0xFFFFu : 0xFFFFFFFFu;
    }
    return true;
}

bool gba_slot_write(uint32_t addr) {
    // Empty slot: selected writes have no effect; deselected writes are also
    // ignored.  Treat the range as mapped so it does not become a false
    // dispatch/unmapped diagnostic.
    return addr >= 0x08000000u && addr < 0x0B000000u;
}

void watch_push(uint8_t write, uint8_t width, uint32_t addr, uint32_t value) {
    if (!watch_addr(addr, width)) return;
    BusWatchEvent& e = g_watch[g_watch_w];
    e.seq = g_ring_seq;
    e.cpu = static_cast<uint8_t>(g_nds_active);
    e.cycles = g_runtime_cycles;
    e.insn = g_insn_count[g_nds_active == NDS_ARM9 ? 0 : 1];
    e.write = write;
    e.width = width;
    e.pc = g_cpu.R[15];
    e.addr = addr;
    e.value = value;
    g_watch_w = (g_watch_w + 1u) % kWatchSize;
    if (g_watch_count < kWatchSize) ++g_watch_count;
}

inline void ring_push(uint8_t write, uint8_t width, uint32_t addr, uint32_t value) {
    if (!NDS_DIAGNOSTIC_RINGS) return;
    BusEvent& e = g_ring[g_ring_w];
    e.seq = ++g_ring_seq;
    e.cpu = static_cast<uint8_t>(g_nds_active);
    e.write = write;
    e.width = width;
    e.addr = addr;
    e.value = value;
    g_ring_w = (g_ring_w + 1u) % kRingSize;
    watch_push(write, width, addr, value);
}

// Resolve an address to a backing pointer for the active CPU. Returns
// nullptr for unmapped / I-O addresses (handled separately). `len` is the
// access width for bounds checks.
uint8_t* resolve(uint32_t addr, uint32_t len) {
    const bool arm9 = (g_nds_active == NDS_ARM9);

    if (arm9) {
        // ITCM: responds across its virtual region [0, itcm_size) (the DS
        // firmware programs a 32 MB span), with the 32 KB physical backing
        // MIRRORED every 32 KB within that span. itcm_size is the virtual
        // span; the mirror modulus is the physical size (g_itcm.size()).
        if (g_cp15.itcm_enable && g_cp15.itcm_size &&
            addr < 0x02000000u && addr < g_cp15.itcm_size) {
            uint32_t o = addr & static_cast<uint32_t>(g_itcm.size() - 1u);
            if (o + len <= g_itcm.size()) return g_itcm.data() + o;
        }
        // DTCM: at its configured base.
        if (g_cp15.dtcm_enable && g_cp15.dtcm_size &&
            addr >= g_cp15.dtcm_base &&
            addr - g_cp15.dtcm_base < g_cp15.dtcm_size) {
            uint32_t o = addr - g_cp15.dtcm_base;
            if (o + len <= g_dtcm.size()) return g_dtcm.data() + o;
        }
    }

    // Main RAM: 0x02000000-0x02FFFFFF, mirrored at the backing size.
    if (addr >= 0x02000000u && addr < 0x03000000u) {
        uint32_t o = addr & kNdsMainRamMask;
        if (o + len <= g_main_ram.size()) return g_main_ram.data() + o;
    }
#if defined(NDS_BANKED_WRAM)
    if (addr >= 0x03000000u && addr < 0x04000000u) {
        const NdsBusFastWin& w = g_busf_bank[g_nds_active][(addr >> 15) & 511u];
        const uint32_t o = addr & w.mask;
        return w.data && uint64_t{o} + len <= uint64_t{w.mask} + 1u ? w.data + o : nullptr;
    }
#endif
    // Shared WRAM (0x03000000 region) â€” simplified: serve the 32 KB block
    // mirrored. (WRAMCNT split modeling comes with the ARM7 slice.)
    if (addr >= 0x03000000u && addr < 0x03800000u) {
        const uint32_t mode = nds_wramcnt() & 3u;
        if (arm9) {
            if (mode == 0) {
                const uint32_t o = addr & 0x7FFFu;
                if (o + len <= g_shared_wram.size()) return g_shared_wram.data() + o;
            } else if (mode == 1 || mode == 2) {
                const uint32_t base = mode == 1 ? 0x4000u : 0u;
                const uint32_t o = base + (addr & 0x3FFFu);
                if (o + len <= g_shared_wram.size()) return g_shared_wram.data() + o;
            }
        } else {
            if (mode == 0) {
                const uint32_t o = addr & 0xFFFFu;
                if (o + len <= g_arm7_wram.size()) return g_arm7_wram.data() + o;
            } else if (mode == 1 || mode == 2) {
                const uint32_t base = mode == 1 ? 0u : 0x4000u;
                const uint32_t o = base + (addr & 0x3FFFu);
                if (o + len <= g_shared_wram.size()) return g_shared_wram.data() + o;
            } else {
                const uint32_t o = addr & 0x7FFFu;
                if (o + len <= g_shared_wram.size()) return g_shared_wram.data() + o;
            }
        }
    }
    // ARM7-only WRAM: 64 KB at 0x03800000, mirrored up to 0x03FFFFFF
    // (the ARM7 IRQ-vector / stack area at 0x03FFFFxx maps here).
    if (addr >= 0x03800000u && addr < 0x04000000u) {
        uint32_t o = addr & 0x0000FFFFu;
        if (o + len <= g_arm7_wram.size()) return g_arm7_wram.data() + o;
    }
    // ARM9 BIOS (high) / ARM7 BIOS (low).
    if (arm9 && addr >= 0xFFFF0000u) {
        uint32_t o = addr & 0x00000FFFu;
        if (o + len <= g_arm9_bios.size()) return g_arm9_bios.data() + o;
    }
    if (!arm9 && addr < 0x00004000u) {
        uint32_t o = addr & 0x00003FFFu;
        if (o + len <= g_arm7_bios.size()) return g_arm7_bios.data() + o;
    }
    return nullptr;
}

// I/O space (0x04000000-0x04FFFFFF) routes to the register model (io.cpp).
bool is_io(uint32_t addr) { return (addr >= 0x04000000u && addr < 0x05000000u); }

// The two calls below are the whole CPU slow-path I/O funnel, which makes
// them the right place for the MMIO population of pc_profile.h: emu_attrib's
// NDS_EMU_BUS_MMIO bucket prices exactly the accesses that pass through here,
// and the histogram names the registers behind that price. Gated inside the
// note (1-in-kNdsPcMmioGate), no clock, no region.
uint32_t io_read(uint32_t addr, uint32_t width) {
    nds_pc_profile_note_mmio(g_nds_active, addr, false);
    return nds_io_read(addr, width);
}
void io_write(uint32_t addr, uint32_t value, uint32_t width) {
    nds_pc_profile_note_mmio(g_nds_active, addr, true);
    nds_io_write(addr, value, width);
}

void unmapped(uint32_t addr, bool write, uint32_t width, uint32_t value) {
#if defined(NDS_PLATFORM_EXTENSION)
    nds_platform_access(addr, width, write, "unmapped");
#endif
    static int warned = 0;
    if (warned < 64) {
        std::fprintf(stderr, "[bus] ARM%c unmapped %s 0x%08X w=%u%s\n",
                     g_nds_active == NDS_ARM9 ? '9' : '7',
                     write ? "write" : "read", addr, width,
                     write ? "" : " (â†’0)");
        ++warned;
    }
    (void)value;
}

}  // namespace

// Per-CPU last code-fetch PC, for the sequential/non-sequential distinction in
// runtime_code_cycles (a sequential fetch is far cheaper than a branch/refill).
uint32_t g_last_code_pc[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
// C linkage + declared in runtime_arm.h: the inline data-timing fast path
// records the last data address itself (arm7_cycle_combine reads it).
extern "C" uint32_t g_last_data_addr[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
static void reset_arm9_code_timing();

void bus_init() {
#if defined(NDS_ARM9_DYNARMIC)
    nds_arm9_native_clear();
#endif
    g_last_code_pc[0] = g_last_code_pc[1] = 0xFFFFFFFFu;
    g_last_data_addr[0] = g_last_data_addr[1] = 0xFFFFFFFFu;
    reset_arm9_code_timing();
    g_main_ram.assign(kNdsMainRamBytes, 0);
    g_itcm.assign(32u * 1024, 0);
    g_dtcm.assign(16u * 1024, 0);
    g_shared_wram.assign(32u * 1024, 0);
    g_arm7_wram.assign(64u * 1024, 0);
    g_arm9_bios.assign(4u * 1024, 0);
    g_arm7_bios.assign(16u * 1024, 0);
    g_main_ram_generation.assign(g_main_ram.size() / kExecPageSize, 0u);
    g_itcm_generation.assign(g_itcm.size() / kExecPageSize, 0u);
    g_dtcm_generation.assign(g_dtcm.size() / kExecPageSize, 0u);
    g_shared_wram_generation.assign(g_shared_wram.size() / kExecPageSize, 0u);
    g_arm7_wram_generation.assign(g_arm7_wram.size() / kExecPageSize, 0u);
    g_main_ram_written.assign(g_main_ram.size(), 0u);
    g_itcm_written.assign(g_itcm.size(), 0u);
    g_dtcm_written.assign(g_dtcm.size(), 0u);
    g_shared_wram_written.assign(g_shared_wram.size(), 0u);
    g_arm7_wram_written.assign(g_arm7_wram.size(), 0u);
#if defined(NDS_BANKED_WRAM)
    g_bank_ram.assign(size_t{NDS_BANKED_WRAM} * kBankBytes, 0);
    g_bank_ram_written.assign(g_bank_ram.size(), 0u);
    g_bank_ram_generation.assign(g_bank_ram.size() / kExecPageSize, 0u);
    for (auto& cpu : g_bank_map) std::fill(std::begin(cpu), std::end(cpu), int16_t{-1});
#endif
    g_ring_w = 0;
    g_ring_seq = 0;
    g_watch_w = 0;
    g_watch_count = 0;
    g_arm9_bios_generation.assign(g_arm9_bios.size() / kExecPageSize, 0u);
    g_arm7_bios_generation.assign(g_arm7_bios.size() / kExecPageSize, 0u);
    nds_guest_pages_reset();
    bus_fast_refresh();
}

void bus_debug_history_reset() {
    g_ring_w = 0;
    g_ring_seq = 0;
    g_watch_w = 0;
    g_watch_count = 0;
}

// ── Inline bus fast path (B3): exported fast-map windows ───────────────
// The static-inline bus_read_*/bus_write_* layer in runtime_arm.h serves
// main RAM / WRAM / ARM9 TCM directly from these windows while the
// deep-trace policy is off (interactive frontend). Each window mirrors
// resolve()'s mapping for its address range EXACTLY — same backing, same
// mirror mask, same bounds — plus the parallel Tier-3 provenance arrays
// so fast writes preserve written[]/generation semantics byte-for-byte.
// Recomputed whenever a mapping input changes: bus_init (backings are
// (re)allocated), WRAMCNT writes (io.cpp), CP15 control/TCM writes
// (cp15.cpp).

extern "C" {
NdsBusFastWin g_busf_main = {};
uint64_t g_bus_master_write_timestamp = UINT64_MAX;

extern "C" void runtime_before_ram_write(const uint8_t* bytes, uint32_t size, uint64_t time) {
#if defined(NDS_OFFLINE_ARM7)
    if (nds_offline_arm7_active() && !nds_spu_mixing())
        nds_offline_sound_before_write(bytes, size, time);
#else
    (void)bytes; (void)size; (void)time;
#endif
}
NdsBusFastWin g_busf_wram_lo[2] = {};
NdsBusFastWin g_busf_wram_hi[2] = {};
#if defined(NDS_BANKED_WRAM)
NdsBusFastWin g_busf_bank[2][512] = {};
#endif
NdsBusFastWin g_busf_itcm = {};
NdsBusFastWin g_busf_dtcm = {};
uint64_t g_busf_mapping_generation = 0;
uint32_t g_busf_itcm_limit = 0;
uint32_t g_busf_dtcm_base = 0;
uint32_t g_busf_dtcm_limit = 0;
// TCM placement as the DATA-TIMING model sees it (beads-yjp.70 phase 2 B).
// Deliberately NOT the g_busf_* window bounds above: those are clamped to
// the physically allocated backing (DTCM 16 KiB) because they serve bytes,
// while runtime_mem_cycles charges the ARM9's TCM cost over the full
// PROGRAMMED virtual span. Published from bus_fast_refresh(), which every
// path that can move TCM already calls (bus_init, CP15 c1/c9 writes,
// cp15_reset, CP15 savestate import).
uint32_t g_memt_itcm_limit = 0;   // itcm_enable ? itcm_size : 0
uint32_t g_memt_dtcm_base = 0;
uint32_t g_memt_dtcm_size = 0;    // dtcm_enable ? dtcm_size : 0
}

void bus_fast_refresh() {
    ++g_busf_mapping_generation;
    nds_code_remapped();
    g_memt_itcm_limit = g_cp15.itcm_enable ? g_cp15.itcm_size : 0u;
    g_memt_dtcm_base = g_cp15.dtcm_base;
    g_memt_dtcm_size = g_cp15.dtcm_enable ? g_cp15.dtcm_size : 0u;
    if (g_main_ram.empty()) {
        // Boot ordering: cp15_reset can run before bus_init has allocated
        // the backings. Leave every window disabled; bus_init's own
        // refresh (after allocation) publishes the real map.
        g_busf_main = {};
        g_busf_wram_lo[0] = g_busf_wram_lo[1] = {};
        g_busf_wram_hi[0] = g_busf_wram_hi[1] = {};
        g_busf_itcm = {};
        g_busf_dtcm = {};
        g_busf_itcm_limit = g_busf_dtcm_base = g_busf_dtcm_limit = 0u;
        return;
    }
    g_busf_main = {g_main_ram.data(), g_main_ram_written.data(),
                   g_main_ram_generation.data(), kNdsMainRamMask};
    // 0x03800000..0x03FFFFFF: resolve() serves the ARM7 WRAM backing for
    // BOTH CPUs (no arm9 branch there) — mirror that, not hardware lore.
    g_busf_wram_hi[0] = g_busf_wram_hi[1] =
        {g_arm7_wram.data(), g_arm7_wram_written.data(),
         g_arm7_wram_generation.data(), 0x0000FFFFu};
    // 0x03000000..0x037FFFFF per WRAMCNT, exactly resolve()'s split. The
    // 0x4000 window base is 4-KiB-page aligned, so the provenance arrays
    // can be offset the same way (page index stays region-consistent).
    const uint32_t mode = nds_wramcnt() & 3u;
    const auto shared_win = [&](uint32_t base, uint32_t mask) {
        return NdsBusFastWin{g_shared_wram.data() + base,
                             g_shared_wram_written.data() + base,
                             g_shared_wram_generation.data() +
                                 (base >> kExecPageShift),
                             mask};
    };
    switch (mode) {
        case 0:
            g_busf_wram_lo[NDS_ARM9] = shared_win(0u, 0x7FFFu);
            g_busf_wram_lo[NDS_ARM7] =
                {g_arm7_wram.data(), g_arm7_wram_written.data(),
                 g_arm7_wram_generation.data(), 0x0000FFFFu};
            break;
        case 1:
            g_busf_wram_lo[NDS_ARM9] = shared_win(0x4000u, 0x3FFFu);
            g_busf_wram_lo[NDS_ARM7] = shared_win(0u, 0x3FFFu);
            break;
        case 2:
            g_busf_wram_lo[NDS_ARM9] = shared_win(0u, 0x3FFFu);
            g_busf_wram_lo[NDS_ARM7] = shared_win(0x4000u, 0x3FFFu);
            break;
        default:  // mode 3: whole shared block to the ARM7; ARM9 unmapped
            g_busf_wram_lo[NDS_ARM9] = {};
            g_busf_wram_lo[NDS_ARM7] = shared_win(0u, 0x7FFFu);
            break;
    }
#if defined(NDS_BANKED_WRAM)
    for (int cpu = 0; cpu < 2; ++cpu)
        for (uint32_t i = 0; i < kBankWindows; ++i) {
            const int block = g_bank_map[cpu][i];
            g_busf_bank[cpu][i] = block < 0
                ? (i < kBankWindows / 2u ? g_busf_wram_lo[cpu] : g_busf_wram_hi[cpu])
                : NdsBusFastWin{g_bank_ram.data() + block * kBankBytes,
                                g_bank_ram_written.data() + block * kBankBytes,
                                g_bank_ram_generation.data() + block * (kBankBytes >> kExecPageShift),
                                kBankBytes - 1u};
        }
#endif
    // ARM9 TCM, exactly resolve()'s conditions: ITCM responds across its
    // virtual span below main RAM (32 KiB backing mirrored); DTCM is a
    // NON-mirrored window — only the first 16 KiB of its virtual span is
    // backed, the rest falls through (to the slow path here).
    g_busf_itcm = {g_itcm.data(), g_itcm_written.data(),
                   g_itcm_generation.data(), 0x00007FFFu};
    g_busf_dtcm = {g_dtcm.data(), g_dtcm_written.data(),
                   g_dtcm_generation.data(), 0x00003FFFu};
    g_busf_itcm_limit =
        (g_cp15.itcm_enable && g_cp15.itcm_size)
            ? std::min<uint32_t>(g_cp15.itcm_size, 0x02000000u)
            : 0u;
    g_busf_dtcm_base = g_cp15.dtcm_base;
    g_busf_dtcm_limit =
        (g_cp15.dtcm_enable && g_cp15.dtcm_size)
            ? std::min<uint32_t>(g_cp15.dtcm_size,
                                 static_cast<uint32_t>(g_dtcm.size()))
            : 0u;
}

#if defined(NDS_BANKED_WRAM)
void nds_platform_map_banks(const int16_t (&windows)[2][512]) {
    for (int cpu = 0; cpu < 2; ++cpu)
        for (uint32_t i = 0; i < kBankWindows; ++i)
            g_bank_map[cpu][i] = windows[cpu][i] < int(NDS_BANKED_WRAM) ? windows[cpu][i] : int16_t{-1};
    bus_fast_refresh();
}
#endif

// The BIOS images change only through these three. Their pages send the same
// notice as RAM, after the bytes are in place.
static void write_bios(std::vector<uint8_t>& bios, std::vector<uint32_t>& cells,
                       uint32_t offset, const uint8_t* p, uint32_t n) {
    if (!n) return;
    std::memcpy(bios.data() + offset, p, n);
    const uint32_t first = offset >> kExecPageShift;
    const uint32_t last = (offset + n - 1u) >> kExecPageShift;
    for (uint32_t page = first; page <= last; ++page)
        if (++cells[page] == 0u) cells[page] = 1u;
    runtime_note_code_write_pages(cells.data() + first, last - first + 1u);
}

void bus_load_arm9_bios(const uint8_t* p, uint32_t n) {
    if (n > g_arm9_bios.size()) n = static_cast<uint32_t>(g_arm9_bios.size());
    write_bios(g_arm9_bios, g_arm9_bios_generation, 0u, p, n);
}

void bus_load_arm7_bios(const uint8_t* p, uint32_t n) {
    if (n > g_arm7_bios.size()) n = static_cast<uint32_t>(g_arm7_bios.size());
    write_bios(g_arm7_bios, g_arm7_bios_generation, 0u, p, n);
}

void bus_dump_access_ring(uint32_t max_entries) {
    uint32_t count = (g_ring_seq < kRingSize) ? static_cast<uint32_t>(g_ring_seq)
                                              : kRingSize;
    if (max_entries < count) count = max_entries;
    std::fprintf(stderr, "[bus] last %u access(es):\n", count);
    uint32_t start = (g_ring_w + kRingSize - count) % kRingSize;
    for (uint32_t i = 0; i < count; ++i) {
        const BusEvent& e = g_ring[(start + i) % kRingSize];
        std::fprintf(stderr, "  #%llu ARM%c %s%u 0x%08X = 0x%08X\n",
                     static_cast<unsigned long long>(e.seq),
                     e.cpu == 0 ? '9' : '7', e.write ? "W" : "R",
                     e.width, e.addr, e.value);
    }
}

bool bus_get_region(const char* name, BusRegion* out) {
    if (!name || !out) return false;
    if (std::strcmp(name, "mainram") == 0) {
        *out = {g_main_ram.data(), static_cast<uint32_t>(g_main_ram.size())};
        return true;
    }
    if (std::strcmp(name, "wram7") == 0) {
        *out = {g_arm7_wram.data(), static_cast<uint32_t>(g_arm7_wram.size())};
        return true;
    }
    if (std::strcmp(name, "wramshared") == 0) {
        *out = {g_shared_wram.data(), static_cast<uint32_t>(g_shared_wram.size())};
        return true;
    }
    if (std::strcmp(name, "itcm") == 0) {
        *out = {g_itcm.data(), static_cast<uint32_t>(g_itcm.size())};
        return true;
    }
    if (std::strcmp(name, "dtcm") == 0) {
        *out = {g_dtcm.data(), static_cast<uint32_t>(g_dtcm.size())};
        return true;
    }
    const uint8_t* ptr = nullptr;
    uint32_t len = 0;
    if (nds_video_get_region(name, &ptr, &len)) {
        *out = {ptr, len};
        return true;
    }
    return false;
}

bool bus_mod_resolve_ram(int cpu, uint32_t address, uint32_t size,
                         const char** region, uint32_t* offset) {
    const uint8_t* data = nullptr;
    if (!region || !offset || !bus_device_resolve_ram(cpu, address, size, &data)) return false;
    for (const char* name : {"mainram", "wram7", "wramshared", "itcm", "dtcm"}) {
        BusRegion view{};
        if (!bus_get_region(name, &view)) continue;
        const auto begin = reinterpret_cast<uintptr_t>(view.ptr);
        const auto at = reinterpret_cast<uintptr_t>(data);
        if (at >= begin && at - begin <= view.len && size <= view.len - (at - begin)) {
            *region = name; *offset = static_cast<uint32_t>(at - begin); return true;
        }
    }
    return false;
}

bool bus_mod_write_region(const char* name, uint32_t offset,
                          const uint8_t* bytes, uint32_t size) {
    if (!bytes || !size) return false;
    for (const char* ram : {"mainram", "wram7", "wramshared", "itcm", "dtcm"}) {
        if (std::strcmp(name, ram)) continue;
        BusRegion view{};
        if (!bus_get_region(ram, &view) || offset > view.len || size > view.len - offset) return false;
        auto* target = const_cast<uint8_t*>(view.ptr) + offset;
        std::memcpy(target, bytes, size);
        note_ram_write(target, size); // all translated/live/native code observes it
        return true;
    }
    return nds_video_mod_write_region(name, offset, bytes, size);
}

bool bus_savestate_export(NdsBusMemorySnapshot* out) {
    if (!out) return false;
#if defined(NDS_PLATFORM_EXTENSION)
    return false;  // The state format describes a DS; refuse, never write half a machine.
#endif
    out->main_ram = g_main_ram;
    out->itcm = g_itcm;
    out->dtcm = g_dtcm;
    out->shared_wram = g_shared_wram;
    out->arm7_wram = g_arm7_wram;
    out->arm9_bios = g_arm9_bios;
    out->arm7_bios = g_arm7_bios;
    out->main_ram_written = g_main_ram_written;
    out->itcm_written = g_itcm_written;
    out->dtcm_written = g_dtcm_written;
    out->shared_wram_written = g_shared_wram_written;
    out->arm7_wram_written = g_arm7_wram_written;
    out->main_ram_generation = g_main_ram_generation;
    out->itcm_generation = g_itcm_generation;
    out->dtcm_generation = g_dtcm_generation;
    out->shared_wram_generation = g_shared_wram_generation;
    out->arm7_wram_generation = g_arm7_wram_generation;
    return true;
}

bool bus_savestate_import(const NdsBusMemorySnapshot& in, std::string* error) {
#if defined(NDS_ARM9_DYNARMIC)
    // Cached generation pointers must die before backing vectors are replaced.
    nds_arm9_native_clear();
#endif
    auto fail = [&](const char* message) {
        if (error) *error = message;
        return false;
    };
    if (in.main_ram.size() != kNdsMainRamBytes ||
        in.itcm.size() != 32u * 1024u ||
        in.dtcm.size() != 16u * 1024u ||
        in.shared_wram.size() != 32u * 1024u ||
        in.arm7_wram.size() != 64u * 1024u ||
        in.arm9_bios.size() != 4u * 1024u ||
        in.arm7_bios.size() != 16u * 1024u)
        return fail("savestate memory backing size mismatch");
    if (in.main_ram_written.size() != in.main_ram.size() ||
        in.itcm_written.size() != in.itcm.size() ||
        in.dtcm_written.size() != in.dtcm.size() ||
        in.shared_wram_written.size() != in.shared_wram.size() ||
        in.arm7_wram_written.size() != in.arm7_wram.size())
        return fail("savestate memory provenance size mismatch");
    if (in.main_ram_generation.size() != in.main_ram.size() / kExecPageSize ||
        in.itcm_generation.size() != in.itcm.size() / kExecPageSize ||
        in.dtcm_generation.size() != in.dtcm.size() / kExecPageSize ||
        in.shared_wram_generation.size() !=
            in.shared_wram.size() / kExecPageSize ||
        in.arm7_wram_generation.size() !=
            in.arm7_wram.size() / kExecPageSize)
        return fail("savestate memory generation size mismatch");

    g_main_ram = in.main_ram;
    g_itcm = in.itcm;
    g_dtcm = in.dtcm;
    g_shared_wram = in.shared_wram;
    g_arm7_wram = in.arm7_wram;
    g_arm9_bios = in.arm9_bios;
    g_arm7_bios = in.arm7_bios;
    g_main_ram_written = in.main_ram_written;
    g_itcm_written = in.itcm_written;
    g_dtcm_written = in.dtcm_written;
    g_shared_wram_written = in.shared_wram_written;
    g_arm7_wram_written = in.arm7_wram_written;
    g_main_ram_generation = in.main_ram_generation;
    g_itcm_generation = in.itcm_generation;
    g_dtcm_generation = in.dtcm_generation;
    g_shared_wram_generation = in.shared_wram_generation;
    g_arm7_wram_generation = in.arm7_wram_generation;
    reset_arm9_code_timing();
    nds_guest_pages_reset();
    bus_fast_refresh();
    runtime_note_code_write();
    return true;
}

// True for writable regions that can hold guest-copied executable code â€”
// the Tier-3 dirty-RAM interpreter runs from these. Branches on the active
// CPU for ARM9 ITCM (mirrored across its virtual span). Keeps the
// memory-map authority in the bus so Tier-3 can't drift from resolve().
bool bus_addr_is_writable_ram(uint32_t addr) {
    uint8_t* ptr = resolve(addr, 1u);
    uint32_t offset = 0;
    if (ptr && generation_for_ptr(ptr, &offset) != nullptr) return true;
    return nds_vram_exec_writable(g_nds_active == NDS_ARM7 ? 7 : 9, addr);
}

bool bus_range_is_executable(uint32_t addr, uint32_t size) {
    if (!size || uint64_t{addr} + size > (uint64_t{1} << 32)) return false;
    // resolve() includes the selected CPU's BIOS, RAM and TCM aliases, but
    // never I/O or unmapped/open-bus addresses. VRAM has its own map owner.
    if (resolve(addr, size)) return true;
    const int cpu = g_nds_active == NDS_ARM7 ? 7 : 9;
    return nds_vram_exec_writable(cpu, addr) &&
           nds_vram_exec_writable(cpu, addr + size - 1u);
}

bool bus_addr_has_write_provenance(uint32_t addr) {
    return bus_range_has_write_provenance(addr, 1u);
}

bool bus_range_has_write_provenance(uint32_t addr, uint32_t size) {
    if (size == 0u) return false;
    uint32_t offset = 0u;
    while (offset < size) {
        const uint32_t at = addr + offset;
        const uint32_t page_left =
            kExecPageSize - (at & (kExecPageSize - 1u));
        const uint32_t chunk = std::min(size - offset, page_left);
        uint8_t* live = resolve(at, chunk);
        if (!live && nds_vram_range_has_write_provenance(
                         g_nds_active == NDS_ARM7 ? 7 : 9, at, chunk)) {
            offset += chunk;
            continue;
        }
        uint32_t written_offset = 0u;
        std::vector<uint8_t>* written =
            live ? written_for_ptr(live, &written_offset) : nullptr;
        if (!written || written_offset + chunk > written->size() ||
            !std::all_of(written->begin() + written_offset,
                         written->begin() + written_offset + chunk,
                         [](uint8_t value) { return value != 0u; }))
            return false;
        offset += chunk;
    }
    return true;
}

uint32_t bus_exec_page_generation(uint32_t addr) {
    // Fast path over the published fast-map windows (beads-yjp.70 phase 2 B).
    // The dispatch guard calls this once per validated page on every bank
    // entry, and the slow route is a full resolve() region decode followed by
    // generation_for_ptr()'s linear scan over five backings comparing raw
    // pointers. A window carries the SAME parallel generation vector at the
    // SAME page index (bus_fast_refresh publishes it from the same
    // g_*_generation vector, offset the same way), and window acceptance is a
    // subset of resolve()'s, so this returns the identical value or defers.
    {
        uint32_t off = 0u;
        const NdsBusFastWin* w = nds_busf_classify(addr, &off);
        if (w && w->data && w->gen) return w->gen[off >> kExecPageShift];
    }
    uint8_t* ptr = resolve(addr, 1u);
    if (ptr) return page_generation_for_ptr(ptr);
    return nds_vram_exec_page_generation(
        g_nds_active == NDS_ARM7 ? 7 : 9, addr);
}

uint32_t bus_physical_page_count() {
    uint32_t count = 0u;
    for (const auto* cells : kPhysicalPages) count += static_cast<uint32_t>(cells->size());
    return count;
}

int bus_physical_page(const uint32_t* cell) {
    const uintptr_t at = reinterpret_cast<uintptr_t>(cell);
    uint32_t first = 0u;
    for (const auto* cells : kPhysicalPages) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(cells->data());
        if (at >= base && at - base < cells->size() * sizeof(uint32_t))
            return static_cast<int>(first + (at - base) / sizeof(uint32_t));
        first += static_cast<uint32_t>(cells->size());
    }
    return -1;
}

const uint32_t* bus_page_cell(int cpu, uint32_t addr) {
    const NdsCpu old = g_nds_active;
    g_nds_active = cpu == 7 ? NDS_ARM7 : NDS_ARM9;
    const uint8_t* ptr = resolve(addr, 1u);
    g_nds_active = old;
    if (!ptr) return nullptr;
    uint32_t offset = 0u;
    if (const auto* cells = generation_for_ptr(ptr, &offset))
        return cells->data() + (offset >> kExecPageShift);
    const auto& bios = cpu == 7 ? g_arm7_bios : g_arm9_bios;
    const auto& cells = cpu == 7 ? g_arm7_bios_generation : g_arm9_bios_generation;
    return cells.data() + (static_cast<uint32_t>(ptr - bios.data()) >> kExecPageShift);
}

// Bulk read of live guest bytes for diagnostics, resolving once per aligned
// page instead of per byte. The coverage capture used to pull its 4 KiB pages
// through bus_debug_read8 one byte at a time -- 4096 calls, each swapping the
// active CPU and re-resolving the address -- which the owner saw in play as a
// visible hitch the first time new content ran (registering a save file runs
// fresh flash code, so a burst of never-seen pages all paid it at once).
bool bus_debug_copy(int cpu, uint32_t addr, uint8_t* dst, uint32_t size) {
    if (!dst || size == 0u) return false;
    const NdsCpu old = g_nds_active;
    g_nds_active = (cpu == 7) ? NDS_ARM7 : NDS_ARM9;
    bool complete = true;
    uint32_t offset = 0u;
    while (offset < size) {
        const uint32_t at = addr + offset;
        const uint32_t page_left = kExecPageSize - (at & (kExecPageSize - 1u));
        const uint32_t chunk = std::min(size - offset, page_left);
        if (const uint8_t* live = resolve(at, chunk)) {
            std::memcpy(dst + offset, live, chunk);
        } else {
            // Not plain RAM (VRAM window, I/O, unmapped). Fall back per byte so
            // the caller still gets the guest's view rather than stale bytes.
            for (uint32_t i = 0; i < chunk; ++i)
                dst[offset + i] = bus_debug_read8(cpu, at + i);
            complete = false;
        }
        offset += chunk;
    }
    g_nds_active = old;
    return complete;
}

bool bus_live_bytes_equal(uint32_t addr, const uint8_t* expected,
                          uint32_t size) {
    if (!expected || size == 0u) return false;
    uint32_t offset = 0u;
    while (offset < size) {
        // Every writable executable backing is page-aligned and page-sized.
        // Staying within a 4 KiB virtual page also avoids crossing an ITCM or
        // RAM mirror boundary in a single resolve() call.
        const uint32_t at = addr + offset;
        const uint32_t page_left = kExecPageSize - (at & (kExecPageSize - 1u));
        const uint32_t chunk = std::min(size - offset, page_left);
        uint8_t* live = resolve(at, chunk);
        if (live) {
            if (std::memcmp(live, expected + offset, chunk) != 0)
                return false;
        } else if (!nds_vram_live_bytes_equal(
                       g_nds_active == NDS_ARM7 ? 7 : 9, at,
                       expected + offset, chunk)) {
            return false;
        }
        offset += chunk;
    }
    return true;
}

BusExecProvenance bus_debug_exec_provenance(int cpu, uint32_t addr) {
    const NdsCpu old = g_nds_active;
    g_nds_active = cpu == 7 ? NDS_ARM7 : NDS_ARM9;
    BusExecProvenance result{};
    result.writable = bus_addr_is_writable_ram(addr);
    result.generation = bus_exec_page_generation(addr);
    result.written = result.generation != 0u;
    g_nds_active = old;
    return result;
}

uint8_t bus_debug_read8(int cpu, uint32_t addr) {
    NdsCpu old = g_nds_active;
    g_nds_active = (cpu == 7) ? NDS_ARM7 : NDS_ARM9;
    uint8_t v = 0;
    if (uint8_t* p = resolve(addr, 1)) v = *p;
    else if (nds_video_address(addr))
        v = static_cast<uint8_t>(nds_video_read(cpu == 7 ? 7 : 9, addr, 1));
    else if (nds_wifi_address(cpu, addr))
        v = static_cast<uint8_t>(nds_wifi_read(addr, 1, (nds_powercontrol7() & 2u) != 0u));
    else if (is_io(addr)) v = static_cast<uint8_t>(io_read(addr, 1));
    g_nds_active = old;
    return v;
}

uint32_t bus_debug_watch_copy(BusWatchEvent* out, uint32_t max_entries) {
    if (!out || max_entries == 0) return 0;
    uint32_t count = g_watch_count;
    if (count > max_entries) count = max_entries;
    uint32_t start = (g_watch_w + kWatchSize - count) % kWatchSize;
    for (uint32_t i = 0; i < count; ++i)
        out[i] = g_watch[(start + i) % kWatchSize];
    return count;
}

// â”€â”€ C ABI: the generated banks call these â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

extern "C" uint32_t bus_read_u32_slow(uint32_t addr) {
    // Guest memory SLOW path: the inline B3 window in runtime_arm.h missed
    // (or deep trace forced it here). Independently gated, NOT on the
    // scheduler round sampler -- these fire thousands of times inside one
    // round, so riding that gate would time every one of them on a sampled
    // round and inflate the round total. A non-additive breakdown of
    // NDS_EMU_EXEC_*, exactly as cache_ns is of class_ns.
    NdsEmuBusRegion emu_bus(addr);
    uint32_t v;
    if (uint8_t* p = resolve(addr, 4)) { std::memcpy(&v, p, 4); }
    else if (nds_video_address(addr)) v = nds_video_read(g_nds_active == NDS_ARM7 ? 7 : 9, addr, 4);
    else if (gba_slot_read(addr, 4, &v)) {}
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        v = nds_wifi_read(addr, 4, (nds_powercontrol7() & 2u) != 0u);
    else if (is_io(addr)) v = io_read(addr, 4);
    else { unmapped(addr, false, 4, 0); v = 0; }
    ring_push(0, 4, addr, v);
    return v;
}

extern "C" uint16_t bus_read_u16_slow(uint32_t addr) {
    NdsEmuBusRegion emu_bus(addr);
    uint16_t v;
    if (uint8_t* p = resolve(addr, 2)) { std::memcpy(&v, p, 2); }
    else { uint32_t x; if (nds_video_address(addr)) v = static_cast<uint16_t>(nds_video_read(g_nds_active == NDS_ARM7 ? 7 : 9, addr, 2));
    else if (gba_slot_read(addr, 2, &x)) v = static_cast<uint16_t>(x);
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        v = static_cast<uint16_t>(nds_wifi_read(addr, 2, (nds_powercontrol7() & 2u) != 0u));
    else if (is_io(addr)) v = static_cast<uint16_t>(io_read(addr, 2));
    else { unmapped(addr, false, 2, 0); v = 0; } }
    ring_push(0, 2, addr, v);
    return v;
}

extern "C" uint8_t bus_read_u8_slow(uint32_t addr) {
    NdsEmuBusRegion emu_bus(addr);
    uint8_t v;
    if (uint8_t* p = resolve(addr, 1)) { v = *p; }
    else { uint32_t x; if (nds_video_address(addr)) v = static_cast<uint8_t>(nds_video_read(g_nds_active == NDS_ARM7 ? 7 : 9, addr, 1));
    else if (gba_slot_read(addr, 1, &x)) v = static_cast<uint8_t>(x);
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        v = static_cast<uint8_t>(nds_wifi_read(addr, 1, (nds_powercontrol7() & 2u) != 0u));
    else if (is_io(addr)) v = static_cast<uint8_t>(io_read(addr, 1));
    else { unmapped(addr, false, 1, 0); v = 0; } }
    ring_push(0, 1, addr, v);
    return v;
}

extern "C" void bus_write_u32_slow(uint32_t addr, uint32_t val) {
    NdsEmuBusRegion emu_bus(addr);
    ring_push(1, 4, addr, val);
    if (uint8_t* p = resolve(addr, 4)) {
        if (addr + 4u > 0x027E0000u && addr < 0x027E0040u) {
            uint32_t old_value;
            std::memcpy(&old_value, p, 4);
            runtime_note_live_write(addr, 4u, old_value, val);
        }
#if defined(NDS_OFFLINE_ARM7)
        runtime_before_ram_write(p, 4u, runtime_ram_write_time());
#endif
        std::memcpy(p, &val, 4);
        note_ram_write(p, 4u);
    }
    else if (nds_video_address(addr)) nds_video_write(g_nds_active == NDS_ARM7 ? 7 : 9, addr, val, 4);
    else if (gba_slot_write(addr)) {}
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        nds_wifi_write(addr, val, 4, (nds_powercontrol7() & 2u) != 0u);
    else if (is_io(addr)) io_write(addr, val, 4);
    else unmapped(addr, true, 4, val);
}

extern "C" void bus_write_u16_slow(uint32_t addr, uint16_t val) {
    NdsEmuBusRegion emu_bus(addr);
    ring_push(1, 2, addr, val);
    if (uint8_t* p = resolve(addr, 2)) {
        if (addr + 2u > 0x027E0000u && addr < 0x027E0040u) {
            uint16_t old_value;
            std::memcpy(&old_value, p, 2);
            runtime_note_live_write(addr, 2u, old_value, val);
        }
#if defined(NDS_OFFLINE_ARM7)
        runtime_before_ram_write(p, 2u, runtime_ram_write_time());
#endif
        std::memcpy(p, &val, 2);
        note_ram_write(p, 2u);
    }
    else if (nds_video_address(addr)) nds_video_write(g_nds_active == NDS_ARM7 ? 7 : 9, addr, val, 2);
    else if (gba_slot_write(addr)) {}
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        nds_wifi_write(addr, val, 2, (nds_powercontrol7() & 2u) != 0u);
    else if (is_io(addr)) io_write(addr, val, 2);
    else unmapped(addr, true, 2, val);
}

extern "C" void bus_write_u8_slow(uint32_t addr, uint8_t val) {
    NdsEmuBusRegion emu_bus(addr);
    ring_push(1, 1, addr, val);
    if (uint8_t* p = resolve(addr, 1)) {
        if (addr >= 0x027E0000u && addr < 0x027E0040u)
            runtime_note_live_write(addr, 1u, *p, val);
#if defined(NDS_OFFLINE_ARM7)
        runtime_before_ram_write(p, 1u, runtime_ram_write_time());
#endif
        *p = val;
        note_ram_write(p, 1u);
    }
    else if (nds_video_address(addr)) nds_video_write(g_nds_active == NDS_ARM7 ? 7 : 9, addr, val, 1);
    else if (gba_slot_write(addr)) {}
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        nds_wifi_write(addr, val, 1, (nds_powercontrol7() & 2u) != 0u);
    else if (is_io(addr)) io_write(addr, val, 1);
    else unmapped(addr, true, 1, val);
}

uint32_t bus_device_read32(int cpu, uint32_t addr) {
    const NdsCpu old = g_nds_active;
    g_nds_active = cpu == 7 ? NDS_ARM7 : NDS_ARM9;
    const uint32_t value = bus_read_u32(addr);
    g_nds_active = old;
    return value;
}

namespace {
struct DeviceWriteScope {
    const NdsCpu cpu=g_nds_active;
    const unsigned long long cycles=g_runtime_cycles;
    const uint64_t master=g_bus_master_write_timestamp;
    DeviceWriteScope(int target,uint64_t time) {
        g_bus_master_write_timestamp=time!=UINT64_MAX?time:
            master!=UINT64_MAX?master:(cpu==NDS_ARM9?cycles>>NDS_ARM9_CLOCK_SHIFT:cycles);
        g_nds_active=target==7?NDS_ARM7:NDS_ARM9;
        g_runtime_cycles=g_nds_active==NDS_ARM9?
            g_bus_master_write_timestamp<<NDS_ARM9_CLOCK_SHIFT:g_bus_master_write_timestamp;
    }
    ~DeviceWriteScope() {
        g_nds_active=cpu;g_runtime_cycles=cycles;g_bus_master_write_timestamp=master;
    }
};
}

void bus_device_write32(int cpu, uint32_t addr, uint32_t value, uint64_t time) {
    DeviceWriteScope context(cpu,time);
    bus_write_u32(addr, value);
}

void bus_device_write16(int cpu, uint32_t addr, uint16_t value, uint64_t time) {
    DeviceWriteScope context(cpu,time);
    bus_write_u16(addr, value);
}

bool bus_device_resolve_ram(int cpu, uint32_t addr, uint32_t size, const uint8_t** data) {
    if (!data || !size || uint64_t{addr}+size > uint64_t{UINT32_MAX}+1u) return false;
    const NdsCpu old = g_nds_active;
    g_nds_active = cpu == 7 ? NDS_ARM7 : NDS_ARM9;
    uint32_t first=0, last=0;
    const auto* window=nds_busf_classify(addr, &first);
    const auto* end=nds_busf_classify(addr+size-1u, &last);
    const bool valid=window && window==end && window->data &&
        uint64_t{first}+size <= uint64_t{window->mask}+1u && last==first+size-1u &&
        !(cpu != 7 && window != &g_busf_dtcm && window != &g_busf_itcm &&
          g_busf_dtcm_limit && uint64_t{addr}<uint64_t{g_busf_dtcm_base}+g_busf_dtcm_limit &&
          uint64_t{addr}+size>g_busf_dtcm_base);
    if (valid) *data=window->data+first;
    g_nds_active = old;
    return valid;
}

void bus_patch_arm9_bios(uint32_t offset, const uint8_t* p, uint32_t n) {
    if (uint64_t{offset} + n > g_arm9_bios.size()) return;
    write_bios(g_arm9_bios, g_arm9_bios_generation, offset, p, n);
}

// What memory accesses and code fetches cost.
#include "nds_bus_cycles.inl"
