#pragma once

#include <cstdint>

void nds_vram_reset();
void nds_vram_map(unsigned bank, uint8_t value);
uint8_t nds_vramcnt(unsigned bank);
uint8_t nds_vramstat();

bool nds_video_address(uint32_t addr);
uint32_t nds_video_read(int cpu, uint32_t addr, uint32_t width);
void nds_video_write(int cpu, uint32_t addr, uint32_t value, uint32_t width);

// Guest-written VRAM may be used as executable storage (notably by ARM7).
// These helpers expose physical-backing provenance without teaching the CPU
// bus about VRAM bank mappings. A range is accepted only when every byte maps
// to exactly one physical bank and was written by the guest after reset.
bool nds_vram_exec_writable(int cpu, uint32_t addr);
bool nds_vram_range_has_write_provenance(int cpu, uint32_t addr,
                                         uint32_t size);
uint32_t nds_vram_exec_page_generation(int cpu, uint32_t addr);
bool nds_vram_live_bytes_equal(int cpu, uint32_t addr,
                               const uint8_t* expected, uint32_t size);

bool nds_video_get_region(const char* name, const uint8_t** ptr, uint32_t* len);
bool nds_video_mod_write_region(const char* name, uint32_t offset,
                                 const uint8_t* bytes, uint32_t size);

// Always-on palette change history. Every guest palette store that changes a
// 16-bit entry is recorded with the display frame and scanline it landed on,
// so an observer can attribute animated colours retroactively instead of
// arming a capture. Index is the halfword slot in the 2 KiB palette space:
// 0..255 engine A BG, 256..511 engine A OBJ, 512..767 engine B BG and
// 768..1023 engine B OBJ. Sequence numbers are monotonic for the process
// lifetime: this is observer history, not device state, so a console reset or
// savestate load does not clear it.
struct NdsPaletteChange {
    uint64_t seq;
    uint64_t frame;
    uint16_t line;
    uint16_t index;
    uint16_t old_value;
    uint16_t new_value;
};
constexpr uint32_t NDS_PALETTE_CHANGE_RING = 32768u;
// Total changes recorded so far (the next event's sequence number).
uint64_t nds_vram_palette_change_total();
// Copy up to max retained events with seq >= from_seq, oldest first.
uint32_t nds_vram_palette_changes(uint64_t from_seq, uint32_t max,
                                  NdsPaletteChange* out);

// Always-on history of every VRAMCNT remap, with the display frame and
// scanline it landed on: it shows which 3D frames an upload overlapped.
// Recorded in builds with diagnostic rings.
struct NdsVramRemap {
    uint64_t seq;
    uint64_t frame;
    uint16_t line;
    uint8_t bank;
    uint8_t old_value;
    uint8_t new_value;
};
constexpr uint32_t NDS_VRAM_REMAP_RING = 16384u;
uint64_t nds_vram_remap_total();
// Copy up to max retained events with seq >= from_seq, oldest first.
uint32_t nds_vram_remaps(uint64_t from_seq, uint32_t max, NdsVramRemap* out);

// Renderer-facing mapped views. Addresses are offsets within the named engine
// space and widths are 1/2/4 bytes.
uint32_t nds_vram_read_bg(int engine, uint32_t addr, uint32_t width);
uint32_t nds_vram_read_obj(int engine, uint32_t addr, uint32_t width);
uint32_t nds_vram_read_bg_extpal(int engine, uint32_t addr, uint32_t width);
uint32_t nds_vram_read_obj_extpal(int engine, uint32_t addr, uint32_t width);

// Direct physical palette/OAM views for the software renderer. These remain
// power-gated and are only valid until the next device reset.
const uint8_t* nds_vram_renderer_palette(int engine);
const uint8_t* nds_vram_renderer_oam(int engine);

// Renderer-only flattened address views. A non-null chunk points directly at
// the physical bank backing that 16 KiB virtual window. Legal overlapping
// bank mappings stay null and use the exact OR-combining fallback.
struct NdsVramRendererView {
    const uint8_t* bg[32];
    const uint8_t* obj[16];
};
const NdsVramRendererView* nds_vram_renderer_view(int engine);

// 3D renderer flattened texture views: refresh the OR-combined texture-slot
// space (4 x 128 KiB) / texture-palette-slot space (8 x 16 KiB) into the
// caller's buffer. Unmapped slots read as zero.
void nds_vram_copy_texture(uint8_t* dst);   // 512 KiB
void nds_vram_copy_texpal(uint8_t* dst);    // 128 KiB

// Display-capture unit access (engine A DISPCAPCNT). Capture reads/writes
// the physical bank storage directly, gated only on the bank being mapped
// to LCDC (melonDS DoCapture); it does not go through the CPU mapping.
bool nds_vram_lcdc_mapped(unsigned bank);
uint8_t* nds_vram_bank_data(unsigned bank);
// A capture write can land in a bank later remapped as texture data; bump
// the texture generation so cached flat views refresh.
void nds_vram_note_capture_write();

// Texture-content generation: bumped on any VRAMCNT remap (and reset).
// Banks mapped into the texture/texpal slots are not CPU/DMA-addressable, so
// their contents can only change by being written under another mapping and
// remapped back — every content change is therefore a remap. A caller that
// cached the flat views may skip refreshing while the generation is stable.
uint64_t nds_vram_texture_generation();

// The 3D engine's slots that have a bank: bits 0-3 are the 128 KiB texture
// slots, bits 4-11 the 16 KiB texture-palette slots.
uint16_t nds_vram_texture_slots();
