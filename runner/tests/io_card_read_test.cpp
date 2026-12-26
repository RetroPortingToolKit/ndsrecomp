#include <cstdio>
#include <cstdlib>
#include <vector>

// The production device code, as in io_spi_savestate_test.
#include "../src/io.cpp"

namespace {
constexpr uint32_t kControl = 0x040001A4u, kData = 0x04100010u;
constexpr uint32_t kBusy = 0x80000000u, kReady = 0x00800000u;
unsigned reschedules = 0;
uint64_t slice_end = UINT64_MAX;
bool failed = false;

void expect(bool value, const char* message) {
    if (value) return;
    std::fprintf(stderr, "FAIL: %s\n", message);
    failed = true;
}

uint64_t now() { return g_runtime_cycles >> NDS_ARM9_CLOCK_SHIFT; }

struct Step {
    uint64_t cycle;
    uint32_t address, value;
    bool interrupt;
    bool operator==(const Step& o) const {
        return cycle == o.cycle && address == o.address && value == o.value &&
               interrupt == o.interrupt;
    }
};

struct Machine {
    bool native;
    unsigned stops = 0;
    std::vector<Step> steps;

    explicit Machine(bool native, uint32_t control) : native(native) {
        g_runtime_cycles = 1000;
        nds_io_reset();
        g_exmemcnt[0] = 0;   // the ARM9 owns the cartridge
        g_cart_backup.config.size = 0;
        g_cart_backup.sram.clear();
        g_auxspicnt = 0xC000u;
        g_card_rom.resize(0x10000);
        for (size_t i = 0; i < g_card_rom.size(); ++i)
            g_card_rom[i] = uint8_t(i * 7u + (i >> 8u));
        for (DmaChannel& d : g_dma[0]) d = {};
        g_if[0] = 0;
        slice_end = UINT64_MAX;
        nds_io_write(kControl, control, 4);
    }
    // What the scheduler does between slices.
    void settle() {
        if (!native || nds_next_system_event_time() <= now()) {
            nds_run_system_events(now());
            slice_end = UINT64_MAX;
            ++stops;
        }
    }
    uint32_t read(uint32_t address) {
        settle();
        uint32_t value = 0;
        if (!native ||
            !nds_io_native_card_read(address, 4, g_runtime_cycles, &value))
            value = nds_io_read(address, 4);
        steps.push_back({g_runtime_cycles, address, value, (g_if[0] & 0x80000u) != 0});
        g_runtime_cycles += 14;
        return value;
    }
    // The usual polled copy.
    void copy() {
        for (;;) {
            const uint32_t control = read(kControl);
            if (control & kReady) read(kData);
            if (!(control & kBusy)) return;
        }
    }
};

// 0x200 to 0x4000 bytes, both clock rates, with and without a gap between
// blocks; then a command without data, and the four-byte chip id.
void same_transfer() {
    std::vector<uint32_t> controls;
    for (uint32_t size = 1; size <= 6; ++size)
        for (uint32_t rest : {0x0u, 0x08000000u, 0x00180010u, 0x083F1FFFu})
            controls.push_back(kBusy | (size << 24u) | rest);
    controls.push_back(kBusy | 0x10u);
    controls.push_back(kBusy | 0x07000010u);
    for (uint32_t control : controls) {
        Machine bus(false, control);
        bus.copy();
        Machine quick(true, control);
        quick.copy();
        expect(bus.steps == quick.steps,
               "same words, times and interrupt as reading through the bus");
        expect(bus.steps.back().interrupt, "the transfer ends with its interrupt");
        expect(quick.stops <= 2, "words do not stop the scheduler");
    }
}

constexpr uint32_t kBlock = kBusy | 0x01000000u;

void read_until_owned(Machine& m) {
    while (!(m.read(kControl) & kReady)) {}
    m.read(kData);
    expect(g_card_native_owned, "the next word belongs to the reader");
    expect(nds_next_system_event_time() == UINT64_MAX, "and is not an event");
}

// Arming a cartridge DMA while a word is on its way must still start it.
void dma_takes_over() {
    Machine m(true, kBlock);
    read_until_owned(m);
    const uint64_t due = g_card_deadline;
    g_dma[0][1].start_mode = 5u;
    nds_io_write(0x040000BCu, 0x02000000u, 4);   // any write returns the event
    g_dma[0][1].cnt = 0xAF000001u;
    expect(!g_card_native_owned && slice_end == due &&
           nds_next_system_event_time() == due, "a write returns the event");
    uint32_t value = 0;
    g_runtime_cycles = (due + 1u) << NDS_ARM9_CLOCK_SHIFT;
    expect(!nds_io_native_card_read(kData, 4, g_runtime_cycles, &value) &&
           !nds_io_native_card_read(kControl, 4, g_runtime_cycles, &value),
           "a word that starts DMA is left to the bus");
    nds_run_system_events(now());
    expect(g_dma[0][1].running, "the DMA starts");
}

// A late write sees the word that was already due.
void late_release() {
    Machine m(true, kBlock);
    read_until_owned(m);
    g_runtime_cycles = (g_card_deadline + 5u) << NDS_ARM9_CLOCK_SHIFT;
    nds_io_write(0x040000BCu, 0, 4);
    expect((g_romctrl & kReady) && g_card_deadline == UINT64_MAX,
           "a word that was due is ready");
}

void restored_state() {
    Machine m(true, kBlock);
    read_until_owned(m);
    NdsIoPeripheralSaveState state;
    std::string error;
    io_peripheral_savestate_export(&state);
    expect(io_peripheral_savestate_import(state, &error), "a state inside a transfer loads");
    expect(!g_card_native_owned && nds_next_system_event_time() == state.card_deadline,
           "and its word is an ordinary event");
}

void other_processor() {
    Machine m(true, kBlock);
    uint32_t value = 0;
    g_exmemcnt[0] = 0x0800u;
    expect(!nds_io_native_card_read(kControl, 4, g_runtime_cycles, &value),
           "the ARM7's cartridge is not read here");
    g_exmemcnt[0] = 0;
    expect(!nds_io_native_card_address(kControl, 1) &&
           !nds_io_native_card_address(0x040001A0u, 4) &&
           !nds_io_native_card_address(kData + 2u, 2), "only whole registers");
}
} // namespace

NdsCpu g_nds_active = NDS_ARM9;
unsigned long long g_runtime_cycles = 0;
extern "C" void nds_reschedule_slice(unsigned long long deadline) {
    ++reschedules;
    if (deadline < slice_end) slice_end = deadline;
}

// Devices the cartridge does not use.
ArmCpuState g_cpu{};
void bus_fast_refresh() {}
extern "C" void runtime_clear_fast_limit() {}
extern "C" void runtime_request_yield_poll() {}
uint64_t scheduler_system_timestamp() { return now(); }
uint64_t scheduler_cpu_cycles(int) { return g_runtime_cycles; }
void scheduler_performance_io_fence() {}
uint32_t nds_gpu2d_read(uint32_t, uint32_t) { return 0; }
void nds_gpu2d_write(uint32_t, uint32_t, uint32_t) {}
void nds_gpu2d_reset() {}
void nds_gpu2d_stop() {}
bool nds_gpu3d_reg_addr(uint32_t) { return false; }
uint32_t nds_gpu3d_read(uint32_t, uint32_t) { return 0; }
void nds_gpu3d_write(uint32_t, uint32_t, uint32_t) {}
void nds_gpu3d_check_fifo_dma() {}
void nds_gpu3d_check_fifo_irq() {}
void nds_gpu3d_reset() {}
void nds_gpu3d_set_power(uint16_t) {}
uint32_t nds_spu_read(uint32_t, uint32_t) { return 0; }
void nds_spu_write(uint32_t, uint32_t, uint32_t) {}
void nds_spu_reset() {}
void nds_spu_stop() {}
uint8_t nds_vramcnt(unsigned) { return 0; }
uint8_t nds_vramstat() { return 0; }
void nds_vram_map(unsigned, uint8_t) {}
void nds_vram_reset() {}
void nds_wifi_rebind_firmware(const uint8_t*, uint32_t) {}
void nds_wifi_reset() {}
void nds_wifi_set_power_control(bool, uint64_t) {}
extern "C" uint32_t runtime_code_cycles(uint32_t) { return 1; }
bool nds_battery_save_write_atomic(const std::string&, const uint8_t*, size_t, std::string*) { std::abort(); }

int main() {
    same_transfer();
    dma_takes_over();
    late_release();
    restored_state();
    other_processor();
    if (!failed) std::puts("cartridge reads match the bus");
    return failed ? 1 : 0;
}
