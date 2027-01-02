#include "gpu2d.h"
#include "gpu3d.h"
#include "io.h"
#include "runtime_arm.h"
#include "savestate.h"
#include "vram.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

// The production batch entry point links the normal Main-RAM window. These
// focused checks use register/native-operation ingress and need no guest RAM.
NdsBusFastWin g_busf_main{};
extern uint32_t nds_video_test_irq_flags[2];

namespace {
constexpr uint32_t kGxIrq = 1u << 21;

void expect(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
void fifo(uint32_t value) { nds_gpu3d_write(0x04000400u, value, 4); }
void op(uint8_t command, std::initializer_list<uint32_t> parameters = {}) {
    nds_gpu3d_native_operation(command, {parameters.begin(), parameters.size()});
}
uint32_t xy(int16_t x, int16_t y) {
    return uint16_t(x) | (uint32_t(uint16_t(y)) << 16);
}
NdsGpu3dSaveState save() {
    NdsGpu3dSaveState result;
    std::string error;
    expect(gpu3d_savestate_export(&result, &error), error.c_str());
    expect(!result.native_geometry.empty(), "native production bridge must serialize its geometry service");
    expect(gpu3d_savestate_validate(result, &error), error.c_str());
    return result;
}
void load(const NdsGpu3dSaveState& state) {
    std::string error;
    expect(gpu3d_savestate_import(state, &error), error.c_str());
}
void render_pending() {
    nds_gpu3d_vblank();
    nds_gpu3d_vcount215();
    nds_gpu3d_vcount144();
    nds_gpu3d_start_frame();
}
void triangle(uint16_t color) {
    op(0x10, {0}); op(0x15);  // projection identity
    op(0x10, {2}); op(0x15);  // position/direction identity
    op(0x60, {0xBFFF0000u});
    op(0x29, {(31u << 16) | (1u << 6) | (1u << 7)});
    op(0x20, {color}); op(0x40, {0});
    op(0x23, {xy(-1024, -1024), 0});
    op(0x23, {xy(1024, -1024), 0});
    op(0x23, {xy(0, 1024), 0});
    op(0x41); op(0x50, {0});
}

void poll_irq_and_partial_command_roundtrip() {
    nds_gpu3d_reset();
    nds_video_test_irq_flags[0] = nds_video_test_irq_flags[1] = 0;
    nds_gpu3d_write(0x04000600u, 2u << 30, 4);  // empty FIFO IRQ
    expect((nds_video_test_irq_flags[0] & kGxIrq) != 0,
           "empty-FIFO IRQ reaches the production ARM9 callback");
    nds_clear_irq(0, kGxIrq);
    nds_gpu3d_check_fifo_irq();
    expect((nds_video_test_irq_flags[0] & kGxIrq) != 0,
           "acknowledged level IRQ reasserts while the FIFO remains empty");
    nds_gpu3d_write(0x04000603u, 0, 1);  // byte write disables IRQ mode
    nds_clear_irq(0, kGxIrq);
    nds_gpu3d_check_fifo_irq();
    expect((nds_video_test_irq_flags[0] & kGxIrq) == 0 && nds_video_test_irq_flags[1] == 0,
           "disabling FIFO IRQ leaves both CPU callbacks clear");

    // Snapshot a genuinely incomplete packed POS_TEST, continue it, and then
    // repeat from the restored current-build bridge state.
    fifo(0x71u); fifo(xy(0x100, 0x200));
    const auto partial = save();
    auto finish_position = [] {
        fifo(0x300u);
        expect(nds_gpu3d_read(0x04000620u, 4) == 0x100u &&
               nds_gpu3d_read(0x04000624u, 4) == 0x200u &&
               nds_gpu3d_read(0x04000628u, 4) == 0x300u &&
               nds_gpu3d_read(0x0400062Cu, 4) == 0x1000u,
               "result polling publishes the completed native position test");
        expect(nds_gpu3d_read(0x04000621u, 1) == 1u &&
               nds_gpu3d_read(0x04000624u, 2) == 0x200u,
               "native result registers preserve byte and halfword read lanes");
        const auto status = nds_gpu3d_read(0x04000600u, 4);
        expect((status & ((1u << 25) | (1u << 26))) == ((1u << 25) | (1u << 26)) &&
               (status & (1u << 27)) == 0 && nds_gpu3d_cycles_to_run() == 0,
               "completed result polling exposes an empty, ready native job queue");
    };
    finish_position();
    nds_gpu3d_reset(); load(partial);
    expect(save().native_geometry == partial.native_geometry,
           "partial packed command state roundtrips without alteration");
    finish_position();

    const auto stable = save();
    std::string error;
    auto corrupt = stable;
    corrupt.native_geometry.pop_back();
    expect(!gpu3d_savestate_import(corrupt, &error), "truncated native state is rejected before apply");
    corrupt = stable; corrupt.device[0] ^= 0xFFu;
    expect(!gpu3d_savestate_import(corrupt, &error), "corrupt raster device envelope is rejected before apply");
    const auto unchanged = save();
    expect(unchanged.native_geometry == stable.native_geometry && unchanged.device == stable.device,
           "rejected bridge state leaves both native geometry and raster device unchanged");
}

void rendered_capture_and_pending_swap_roundtrip() {
    nds_vram_reset(); nds_gpu2d_reset(); nds_gpu3d_reset();
    nds_gpu3d_use_soft_renderer(false);
    nds_gpu3d_set_power((1u << 2) | (1u << 3));
    nds_vram_map(0, 0x80u);  // bank A is capture-writable LCDC
    triangle(0x001Fu);
    expect((nds_gpu3d_read(0x04000600u, 4) & (1u << 27)) != 0,
           "submitted native swap remains pending until production VBlank");
    expect(nds_gpu3d_read(0x04000604u, 4) == (3u << 16 | 1u),
           "guest polygon/vertex counters expose the pending native triangle");
    const auto pending = save();
    render_pending();
    const auto red = nds_gpu3d_capture_line(96)[128];
    expect((red & 0x1F3F3F3Fu) == 0x1F00003Fu,
           "production portable raster capture contains the submitted red triangle");

    // Exercise the actual 2D display-capture consumer, not just GetLine.
    nds_gpu2d_write(0x04000000u, 0x00010108u, 4);
    nds_gpu2d_write(0x04000064u, 0x81300000u, 4);  // 256x192, 3D source A, bank A
    nds_gpu2d_render_scanline(0);
    nds_gpu2d_render_scanline(96);
    nds_gpu2d_finish_frame();
    expect(nds_video_read(9, 0x06800000u + (96u * 256u + 128u) * 2u, 2) == 0x801Fu,
           "native red RGB6/alpha5 capture becomes guest-visible RGB5/alpha1 VRAM");

    nds_gpu3d_reset(); load(pending);
    expect((nds_gpu3d_read(0x04000600u, 4) & (1u << 27)) != 0,
           "pending swap survives bridge save/load before VBlank");
    render_pending();
    expect(nds_gpu3d_capture_line(96)[128] == red,
           "restored pending native frame produces the same capture pixel");
    const auto displayed = save();
    triangle(0x03E0u); render_pending();
    expect((nds_gpu3d_capture_line(96)[128] & 0x3F3F3Fu) == 0x003F00u,
           "control frame replaces red with a distinct green triangle");
    load(displayed);
    expect(nds_gpu3d_capture_line(96)[128] == red,
           "loading a displayed native frame immediately rebuilds its raster capture");
}

constexpr uint32_t kRed = 0x001Fu, kGreen = 0x03E0u, kBlue = 0x7C00u;
void quad(uint32_t color, int left, int right) {
    op(0x10, {0}); op(0x15); op(0x10, {2}); op(0x15);
    op(0x60, {0xBFFF0000u});
    op(0x29, {(31u << 16) | (1u << 6) | (1u << 7)});
    op(0x20, {color}); op(0x40, {1});
    for (auto [x, y] : {std::pair{left, -1024}, {right, -1024}, {right, 1024}, {left, 1024}})
        op(0x23, {xy(int16_t(x), int16_t(y)), 0});
}
// Columns of one colour on the middle line, relative to the raster's centre.
struct Extent {
    int first{}, last{};
    bool near(int a, int b) const { return std::abs(first - a) <= 1 && std::abs(last - b) <= 1; }
};
Extent extent(uint32_t color) {
    const int width = nds_gpu3d_output_width();
    const uint32_t wanted = ((color & 31u) ? 0x3Fu : 0u) | ((color & 0x3E0u) ? 0x3F00u : 0u) |
        ((color & 0x7C00u) ? 0x3F0000u : 0u);
    const auto* line = nds_gpu3d_wide_line(96);
    Extent out{width, -width};
    for (int x = 0; x < width; ++x) if ((line[x] >> 24) && (line[x] & 0x3F3F3Fu) == wanted) {
        out.first = std::min(out.first, x - width / 2); out.last = std::max(out.last, x - width / 2);
    }
    return out;
}
std::vector<uint32_t> captured() {
    std::vector<uint32_t> out;
    for (int y = 0; y < 192; ++y) {
        const auto* line = nds_gpu3d_capture_line(y);
        out.insert(out.end(), line, line + 256);
    }
    return out;
}
std::vector<uint32_t> presented() {
    std::vector<uint32_t> out;
    for (int y = 0; y < 192; ++y) {
        const auto* line = nds_gpu3d_wide_line(y);
        out.insert(out.end(), line, line + nds_gpu3d_output_width());
    }
    return out;
}
void start(uint16_t width) {
    nds_gpu3d_reset();
    nds_gpu3d_use_soft_renderer(false);
    nds_gpu3d_set_guest_wide_projection(false);
    expect(nds_gpu3d_set_output_width(width), "test raster width is accepted");
    nds_gpu3d_reset();
    nds_gpu3d_set_power((1u << 2) | (1u << 3));
}
// 1024 units of x are 32 columns at every width. Red is centred, green lies
// between the 256 and 288 column views, blue reaches past the 288 column view.
void scene() { quad(kRed, -1024, 1024); quad(kGreen, 4160, 4480); quad(kBlue, -6400, -4352); }
void expect_scene(int width, const char* message) {
    expect(extent(kRed).near(-32, 31), message);
    expect(extent(kGreen).near(130, 139), message);
    expect(extent(kBlue).near(std::max(-200, -width / 2), -137), message);
}

void state_from_another_raster_width(uint16_t stored, uint16_t running) {
    const int visible = std::min(stored, running);
    start(stored);
    scene(); op(0x50, {0}); render_pending();
    expect_scene(stored, "the stored width draws its own scene");
    const auto picture = captured();
    const auto displayed = save();
    // A submitted frame, and behind it one the guest has only begun.
    quad(kGreen, -1024, 1024); quad(kBlue, -4480, -4160); op(0x50, {0});
    const auto pending = save();
    render_pending();
    const auto next_picture = captured();
    scene();
    op(0x40, {3}); op(0x20, {kGreen});  // half of a quad strip
    op(0x23, {xy(-2048, -1024), 0}); op(0x23, {xy(-2048, 1024), 0});
    op(0x70, {xy(4300, -100), xy(-100, 100), xy(200, 200)});
    const auto begun_counts = nds_gpu3d_read(0x04000604u, 4);
    const auto begun_status = nds_gpu3d_read(0x04000600u, 4);
    const auto begun = save();
    auto finish = [] {
        op(0x23, {xy(-1536, -1024), 0}); op(0x23, {xy(-1536, 1024), 0});
    };
    finish();
    const auto finished_counts = nds_gpu3d_read(0x04000604u, 4);
    op(0x50, {0}); render_pending();
    const auto last_picture = captured();

    start(running);
    load(displayed);
    expect(nds_gpu3d_output_width() == running, "loading keeps the running raster width");
    expect_scene(visible, "first picture after a load is in proportion");
    expect(nds_gpu3d_projected_width() == visible, "the displayed frame names its own columns");
    expect(captured() == picture, "display capture reads the same 256 columns after a load");
    // The render thread may be reading the device when a state replaces it.
    start(running); nds_gpu3d_use_soft_renderer(true);
    load(displayed);
    nds_gpu3d_use_soft_renderer(false); nds_gpu3d_vcount215();
    expect_scene(visible, "a load under the threaded raster is in proportion");
    expect(captured() == picture, "a load under the threaded raster keeps its 256 columns");
    const auto resaved = save();
    const auto first = presented();
    nds_gpu3d_reset(); load(resaved);
    expect(presented() == first, "a state saved right after a load draws the same picture");
    start(stored); load(resaved);
    expect_scene(stored, "a resaved frame is whole again at its first width");
    expect(captured() == picture, "a resaved frame keeps its 256 columns");

    start(running);
    load(pending);
    expect_scene(visible, "displayed frame of a state with a pending swap is in proportion");
    render_pending();
    expect(extent(kGreen).near(-32, 31) && extent(kBlue).near(-140, -131),
           "a frame submitted before the save is in proportion after it");
    expect(captured() == next_picture, "a submitted frame keeps its 256 columns");

    start(running);
    load(begun);
    expect(nds_gpu3d_read(0x04000604u, 4) == begun_counts, "geometry counts of a begun frame survive");
    expect((nds_gpu3d_read(0x04000600u, 4) & 2u) == (begun_status & 2u), "box test result survives");
    finish();
    expect(nds_gpu3d_read(0x04000604u, 4) == finished_counts, "a begun frame continues with equal counts");
    op(0x50, {0}); render_pending();
    expect(extent(kRed).near(-32, 31) && extent(kGreen).near(-64, 139),
           "a begun frame is in proportion after the load");
    expect(captured() == last_picture, "a begun frame keeps its 256 columns");
    scene(); op(0x50, {0}); render_pending();
    expect_scene(running, "frames after the load fill the running width");
    expect(nds_gpu3d_projected_width() == running, "a new frame has every column");
    const auto later = presented();
    const auto settled = save();
    start(running);
    scene(); op(0x50, {0}); render_pending();
    expect(presented() == later, "later frames equal a run that never loaded a state");
    load(settled);
    expect(presented() == later && save().native_geometry == settled.native_geometry &&
               save().device == settled.device,
           "a state of the running width loads bit-identically");
}

// beads-lqa.71, in the production geometry and at a wide raster: a frame whose
// texture bank stays with the CPU is drawn at line 0, and equals the one drawn
// at line 215 whatever the game writes in between.
void late_frame_equals_frame_at_215() {
    bool waited = true;
    auto textured = [](uint32_t slot, int left, int right) {
        op(0x10, {0}); op(0x15); op(0x10, {2}); op(0x15);
        op(0x60, {0xBFFF0000u});
        op(0x2A, {(7u << 26) | (3u << 16) | (slot * 0x4000u)});
        op(0x29, {(31u << 16) | (3u << 6) | (1u << 15)});
        op(0x20, {slot ? 0x03FFu : 0x7FFFu}); op(0x40, {1});
        int corner = 0;
        for (auto [x, y] : {std::pair{left, -1024}, {right, -1024}, {right, 1024}, {left, 1024}}) {
            op(0x22, {xy(corner == 1 || corner == 2 ? 128 : 0, corner > 1 ? 128 : 0)}); ++corner;
            op(0x23, {xy(int16_t(x), int16_t(y)), 0});
        }
    };
    auto frame = [&](bool late, bool power_off) {
        start(448);
        nds_vram_reset();
        nds_vram_map(0, 0x80u);
        for (uint32_t i = 0; i < 64; ++i)
            nds_video_write(9, 0x06800000u + i * 2, 0x8000u | (i * 0x0421u & 0x7FFFu), 2);
        nds_vram_map(0, 0x83u);
        // Only a slot that had its bank since the last frame is awaited.
        if (late) nds_vram_map(1, 0x8Bu);
        nds_vram_map(1, 0x80u);
        nds_gpu3d_write(0x04000060u, 0x89u, 2);
        nds_gpu3d_write(0x04000350u, 0x001F2108u, 4);
        textured(0, -1600, -200); textured(1, 200, 1600); op(0x50, {0});
        nds_gpu3d_vblank();
        const auto before = presented();
        nds_gpu3d_vcount215();
        if (late) {
            waited = waited && presented() == before;
            nds_gpu3d_write(0x04000060u, 0, 2);
            nds_gpu3d_write(0x04000340u, 0x1Fu, 2);
            nds_gpu3d_write(0x04000350u, 0x00007FFFu, 4);
            nds_gpu3d_write(0x04000358u, 0x1Fu, 4);
            for (uint32_t i = 0; i < 64; i += 4) nds_gpu3d_write(0x04000380u + i, 0x1234567Fu, 4);
            scene(); op(0x50, {0});
            if (power_off) nds_gpu3d_set_power(0);
        }
        nds_gpu3d_end_texture_wait();
        nds_gpu3d_start_frame();
        return presented();
    };
    const auto at_215 = frame(false, false);
    expect(std::count(at_215.begin(), at_215.end(), at_215[0]) < int(at_215.size()) - 1000,
           "the reference frame shows its textured quad");
    expect(frame(true, false) == at_215, "a frame drawn at line 0 equals the one drawn at line 215");
    expect(frame(true, true) == at_215, "switching 3D off while waiting does not change the frame");
    expect(waited, "the late frame is not drawn at line 215");
    nds_vram_reset();
    start(256);
}

void wide_projection_follows_the_restored_guest() {
    for (const bool wide : {true, false}) {
        start(448);
        nds_gpu3d_set_guest_wide_projection(wide);
        triangle(0x001Fu); render_pending();
        const auto state = save();
        for (const uint16_t width : {uint16_t(448), uint16_t(320)}) {
            start(width);
            nds_gpu3d_set_guest_wide_projection(!wide);
            load(state);
            expect(nds_gpu3d_guest_wide_projection() == wide,
                   "the flag matches the restored guest code until the title derives it again");
            expect(nds_gpu3d_output_width() == width, "the width stays with the host");
            expect(save().native_geometry == state.native_geometry || width != 448,
                   "an equal width restores the same geometry state");
        }
    }
    start(256);
}
}  // namespace

int main() {
    try {
        poll_irq_and_partial_command_roundtrip();
        rendered_capture_and_pending_swap_roundtrip();
        state_from_another_raster_width(288, 684);
        state_from_another_raster_width(684, 288);
        state_from_another_raster_width(288, 288);
        wide_projection_follows_the_restored_guest();
        late_frame_equals_frame_at_215();
        nds_gpu2d_shutdown_workers();
        std::puts("native production capture, polling/IRQ and current-build bridge savestate passed");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        nds_gpu2d_shutdown_workers();
        return 1;
    }
}
