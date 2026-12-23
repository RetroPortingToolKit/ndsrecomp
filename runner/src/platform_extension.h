#pragma once

// A machine built on the DS runner whose second processor is answered for by
// the host. Opt-in at build time: NDS_PLATFORM_EXTENSION_SOURCES names the
// files that define nds_platform_extension(). Without it nothing here is
// compiled and the runner is the DS it always was.
//
// The runner keeps the ARM9, the shared video, DMA, timers and interrupts. The
// extension decides which images it accepts, establishes the start state, owns
// any register it claims, and answers the ARM9's messages. The image is
// identified by content; no cartridge is inserted.
//
// Nothing may be answered silently: a register, address or message the
// extension does not know ends the run through nds_platform_stop, by name.
//
// Times are system clocks (33.51 MHz), the domain of the scheduler.

#include <cstddef>
#include <cstdint>
#include <string>

struct NdsDirectBootMachine;

struct NdsPlatformExtension {
    const char* id;
    // Refuse any image this build is not made for.
    bool (*accept)(const uint8_t* image, size_t size, const std::string& sha1, std::string* error);
    // Establish the start state after every device has been reset. Saves belong
    // under `saves`: --save-path, or "saves" in the first positional folder.
    bool (*start)(NdsDirectBootMachine& machine, const uint8_t* image, size_t size, const std::string& saves,
                  std::string* error);
    // First look at every I/O access. False leaves it to the DS model.
    bool (*io_read)(int cpu, uint32_t address, uint32_t width, uint32_t* value);
    bool (*io_write)(int cpu, uint32_t address, uint32_t value, uint32_t width);
    // The ARM9 wrote its IPCSYNC nibble.
    void (*ipcsync)(uint8_t nibble, uint64_t now);
    // Drain messages with nds_io_offline_peek / _receive_word and answer with
    // nds_io_offline_reply (io.h). Called between ARM9 slices.
    void (*advance)(uint64_t now);
    uint64_t (*next_event)(uint64_t now);  // UINT64_MAX when none
    void (*vblank)(uint64_t now);
    // A BIOS call of the ARM9, with its registers in g_cpu. True when handled,
    // and the title goes on behind the call; false leaves it to the BIOS image.
    bool (*swi)(uint32_t number);
    // The player closes the window. True when the title was asked to leave and
    // will do so itself; false to leave now.
    bool (*close)();
    // The run is over, however it ended: write what must last. False fails it.
    bool (*finish)();
    // What was provisional or refused and the last messages; printed when the
    // run ends and by the debug server's "platform" command.
    std::string (*summary)();
};
const NdsPlatformExtension& nds_platform_extension();

// Services the runner offers to the extension.
void nds_platform_start_arm9(uint32_t entry, uint32_t sp, uint32_t cpsr);
void nds_platform_sync_out(uint8_t nibble);
void nds_platform_fifo_enable();
#if defined(NDS_BANKED_WRAM)
// Blocks of 32 KiB for each window of 0x03000000..0x03FFFFFF; -1 keeps the DS mapping.
void nds_platform_map_banks(const int16_t (&windows)[2][512]);
#endif
// The title is finished: leave as a DS power-off does, with success.
void nds_platform_end(const char* reason);
// Start the title again from its start state, at the end of this frame. The ARM9
// is left waiting until then; do not answer it.
void nds_platform_restart(const char* reason);
bool nds_platform_restarting();
// Something the extension does not implement: end the run, by name, with failure.
void nds_platform_stop(const std::string& name);
const char* nds_platform_stopped();  // null while running

// Runner internals.
void nds_platform_restarted();
bool nds_platform_swi(uint32_t number);
void nds_platform_access(uint32_t address, uint32_t width, bool write, const char* what);
