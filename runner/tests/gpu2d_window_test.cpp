#include "gpu2d_window.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <vector>

// Compile the production implementation into this focused test with device
// stubs below. This keeps the OBJ-window and compose assertions on the exact
// raster/compositor code rather than a test-only reimplementation.
#include "../src/gpu2d.cpp"

namespace {

std::array<uint8_t, 0x400> g_palette{};
std::array<uint8_t, 0x400> g_oam{};
NdsVramRendererView g_view{};
std::array<uint32_t, 448> g_3d_line{};
std::array<uint32_t, 256> g_capture_reference_line{};
bool g_capture_reference_override = false;
std::array<uint8_t, 0x20000> g_capture_bank{};
bool g_lcdc_mapped = false;
uint16_t g_3d_output_width = 256;
uint64_t g_wide_line_reads = 0;
uint64_t g_native_line_reads = 0, g_attribute_line_reads = 0, g_capture_line_reads = 0;
bool g_3d_visible = true;
uint64_t g_display_sync_requests = 0;
bool g_capture_copy_pending = false, g_capture_saw_stale_copy = false;
uint16_t g_test_powercontrol = 0x8002u;
uint16_t g_3d_render_xpos = 0;
uint32_t g_3d_render_polygon_count = 0;
bool g_3d_projection_has_perspective = false;
// Optional per-test adjustment of the adaptive fixture scene, applied after
// the base registers are written and before the frame is rendered.
std::function<void(Unit&)> g_scene_tweak;

bool require(bool value) { return value; }

NdsGpu2dWindowState make_state(uint32_t dispcnt,
                                std::array<uint8_t, 12>& win) {
    return {dispcnt, win.data()};
}

void raw_rect(std::array<uint8_t, 12>& win, int window,
              uint8_t x_start, uint8_t x_end,
              uint8_t y_start, uint8_t y_end) {
    const int h = window ? 2 : 0;
    const int v = window ? 6 : 4;
    win[h] = x_end;
    win[h + 1] = x_start;
    win[v] = y_end;
    win[v + 1] = y_start;
}

void write16(std::array<uint8_t, 0x400>& bytes, size_t offset,
             uint16_t value) {
    bytes[offset] = static_cast<uint8_t>(value);
    bytes[offset + 1] = static_cast<uint8_t>(value >> 8);
}

void reset_obj_fixture(std::array<uint8_t, 0x4000>& obj_vram) {
    g_unit = {};
    g_unit[0].dispcnt = 0x1000u;  // OBJ enable
    g_oam.fill(0);
    g_palette.fill(0);
    obj_vram.fill(0);
    g_view = {};
    g_view.obj[0] = obj_vram.data();
}

void set_obj(unsigned number, uint16_t a0, uint16_t a1, uint16_t a2) {
    const size_t offset = number * 8u;
    write16(g_oam, offset, a0);
    write16(g_oam, offset + 2u, a1);
    write16(g_oam, offset + 4u, a2);
}

void set_4bpp_index(std::array<uint8_t, 0x4000>& obj_vram,
                     int x, int y, uint8_t index) {
    const size_t offset = static_cast<size_t>(y) * 4u +
                          static_cast<size_t>(x >> 1);
    const uint8_t shift = (x & 1) ? 4u : 0u;
    obj_vram[offset] = static_cast<uint8_t>(
        (obj_vram[offset] & ~(0xFu << shift)) | ((index & 0xFu) << shift));
}

unsigned coverage_count(const std::array<uint8_t, 256>& coverage) {
    unsigned count = 0;
    for (uint8_t value : coverage) count += value != 0u;
    return count;
}

bool test_window_raw_decode() {
    std::array<uint8_t, 12> win{};
    win[8] = 0x01;
    win[9] = 0x02;
    win[10] = 0x04;
    win[11] = 0x08;
    raw_rect(win, 0, 10, 30, 20, 40);
    raw_rect(win, 1, 50, 70, 60, 80);
    auto state = make_state(0xE000u, win);

    if (!require(nds_gpu2d_window_mask(state, 10, 20, true) == 0x01) ||
        !require(nds_gpu2d_window_mask(state, 29, 39, true) == 0x01) ||
        !require(nds_gpu2d_window_mask(state, 30, 20, true) != 0x01) ||
        !require(nds_gpu2d_window_mask(state, 50, 60, true) == 0x02) ||
        !require(nds_gpu2d_window_mask(state, 70, 60, true) != 0x02))
        return false;

    raw_rect(win, 0, 240, 16, 180, 12);
    raw_rect(win, 1, 200, 32, 170, 20);
    state = make_state(0x6000u, win);
    return require(nds_gpu2d_window_mask(state, 250, 190, false) == 0x01) &&
           require(nds_gpu2d_window_mask(state, 4, 4, false) == 0x01) &&
           require(nds_gpu2d_window_mask(state, 128, 96, false) == 0x04) &&
           require(nds_gpu2d_window_mask(state, 220, 180, false) == 0x02);
}

bool test_window_enable_and_precedence() {
    std::array<uint8_t, 12> win{};
    win[8] = 0x01;
    win[9] = 0x02;
    win[10] = 0x04;
    win[11] = 0x08;
    raw_rect(win, 0, 10, 30, 10, 30);
    raw_rect(win, 1, 10, 30, 10, 30);
    auto state = make_state(0x2000u, win);
    if (!require(nds_gpu2d_window_mask(state, 15, 15, true) == 0x01))
        return false;
    state = make_state(0x4000u, win);
    if (!require(nds_gpu2d_window_mask(state, 15, 15, true) == 0x02))
        return false;
    state = make_state(0x8000u, win);
    if (!require(nds_gpu2d_window_mask(state, 15, 15, true) == 0x08) ||
        !require(nds_gpu2d_window_mask(state, 15, 15, false) == 0x04))
        return false;
    state = make_state(0xE000u, win);
    return require(nds_gpu2d_window_mask(state, 15, 15, true) == 0x01) &&
           require(nds_gpu2d_window_mask(state, 15, 15, false) == 0x01) &&
           require(nds_gpu2d_window_mask(state, 5, 5, true) == 0x08) &&
           require(nds_gpu2d_window_mask(state, 5, 5, false) == 0x04);
}

bool test_window_empty_and_scanner_eligibility() {
    std::array<uint8_t, 12> win{};
    win[8] = 0x00;
    win[9] = 0x00;
    win[10] = 0x2Fu;
    win[11] = 0x33u;
    raw_rect(win, 0, 7, 7, 10, 30);
    raw_rect(win, 1, 10, 30, 7, 7);
    auto state = make_state(0xE000u, win);
    if (!require(nds_gpu2d_window_mask(state, 7, 10, false) == 0x2F) ||
        !require(nds_gpu2d_window_mask(state, 10, 7, false) == 0x2F))
        return false;

    // Metroid Prime Hunters scanner: WININ=0x3F3F, WINOUT=0x332F.
    win[8] = 0x3F;
    win[9] = 0x3F;
    win[10] = 0x2F;
    win[11] = 0x33;
    state = make_state(0xE000u, win);
    if (!require(nds_gpu2d_window_mask(state, 0, 0, false) == 0x2F) ||
        !require(nds_gpu2d_window_mask(state, 0, 0, true) == 0x33))
        return false;
    win[11] = 0x32;  // BG0 disabled in potentially reachable OBJ window.
    if (!require(nds_gpu2d_hd_window_metadata(win[11]) == 0xC0u)) return false;
    win[11] = 0x13;  // Effects disabled but BG0 remains visible.
    if (!require(nds_gpu2d_hd_window_metadata(win[11]) == 0u)) return false;
    win[11] = 0x17;  // MPH tutorial/transmission OBJ window mask.
    return require(nds_gpu2d_hd_window_metadata(win[11]) == 0u);
}

bool test_direct_scene_rejects_windows() {
    g_unit = {};
    g_direct_present_enabled = true;
    g_3d_output_width = 448;
    g_3d_render_xpos = 0;
    g_unit[0].dispcnt = 0x00011108u;  // mode 1, BG0/3D, OBJ.
    if (!require(direct_scene_class() == NDS_GPU2D_DIRECT_SUPPORTED))
        return false;

    for (uint32_t windows : {0x2000u, 0x4000u, 0x8000u,
                             NDS_GPU2D_DISPCNT_WINDOW_ENABLE_MASK}) {
        g_unit[0].dispcnt = 0x00011108u | windows;
        if (!require(direct_scene_class() == NDS_GPU2D_DIRECT_WINDOWS))
            return false;
    }

    // MPH scanner state is rejected for windows before its extra BGs can
    // independently reject the direct path.
    g_unit[0].dispcnt = 0x0001FF18u;
    const bool scanner_rejected =
        direct_scene_class() == NDS_GPU2D_DIRECT_WINDOWS;
    g_direct_present_enabled = false;
    g_3d_output_width = 256;
    g_3d_render_xpos = 0;
    return require(scanner_rejected);
}

bool test_direct_scene_rejects_render_xpos() {
    g_unit = {};
    g_direct_present_enabled = true;
    g_3d_output_width = 448;
    g_3d_render_xpos = 1;
    g_unit[0].dispcnt = 0x00011108u;  // mode 1, BG0/3D, OBJ.
    const bool rejected =
        direct_scene_class() == NDS_GPU2D_DIRECT_RENDER_XPOS;
    g_direct_present_enabled = false;
    g_3d_output_width = 256;
    g_3d_render_xpos = 0;
    return require(rejected);
}

bool test_direct_scene_rejects_center_native() {
    g_unit = {};
    g_direct_present_enabled = true;
    g_adaptive_center_native = true;
    g_3d_output_width = 448;
    g_3d_render_xpos = 0;
    g_unit[0].dispcnt = 0x00011108u;  // mode 1, BG0/3D, OBJ.
    const bool rejected =
        direct_scene_class() == NDS_GPU2D_DIRECT_CENTER_NATIVE;
    g_direct_present_enabled = false;
    g_adaptive_center_native = false;
    g_3d_output_width = 256;
    return require(rejected);
}

bool test_direct_scene_centers_low_polygon_frames() {
    g_unit = {};
    g_direct_present_enabled = true;
    g_adaptive_center_max_polygons = 64;
    g_3d_output_width = 448;
    g_3d_render_xpos = 0;
    g_unit[0].dispcnt = 0x00011108u;  // mode 1, BG0/3D, OBJ.

    g_3d_render_polygon_count = 31;
    g_3d_projection_has_perspective = false;
    const bool orthographic_low_polygon_centered =
        direct_scene_class() == NDS_GPU2D_DIRECT_CENTER_NATIVE;

    g_3d_projection_has_perspective = true;
    const bool perspective_low_polygon_allowed =
        direct_scene_class() == NDS_GPU2D_DIRECT_SUPPORTED;

    g_3d_render_polygon_count = 65;
    g_3d_projection_has_perspective = false;
    const bool gameplay_allowed =
        direct_scene_class() == NDS_GPU2D_DIRECT_SUPPORTED;

    g_direct_present_enabled = false;
    g_adaptive_center_max_polygons = 0;
    g_3d_render_polygon_count = 0;
    g_3d_output_width = 256;
    g_3d_projection_has_perspective = false;
    return require(orthographic_low_polygon_centered &&
                   perspective_low_polygon_allowed && gameplay_allowed);
}

bool test_compose_window_effects() {
    Unit unit{};
    unit.evy = 16;
    Pixel top{0x00101010u, 0x01u, 0, 0, 1, true, 1};
    Pixel below{0x00303030u, 0x02u, 0, 1, 2, true};

    unit.bldcnt = 0x01u | (2u << 6u);  // BG0 brighten.
    if (!require(compose(unit, top, below, false) == top.color) ||
        !require(compose(unit, top, below, true) != top.color))
        return false;
    unit.bldcnt = 0x01u | (3u << 6u);  // BG0 darken.
    if (!require(compose(unit, top, below, false) == top.color) ||
        !require(compose(unit, top, below, true) != top.color))
        return false;

    unit.bldcnt = 0x0200u;  // BG1 as second target: forced 3D alpha blend.
    if (!require(compose(unit, top, below, false) != top.color)) return false;
    top.alpha5 = 0;
    top.alpha = 0xFFu;      // Forced semi-transparent OBJ blend.
    top.target = 0x10u;
    unit.eva = 8;
    unit.evb = 8;
    return require(compose(unit, top, below, false) != top.color);
}

bool test_obj_window_coverage() {
    std::array<uint8_t, 0x4000> obj_vram{};
    std::array<Pixel, 256> pixels{};
    std::array<uint8_t, 256> coverage{};

    // Index zero is transparent and produces neither output nor coverage.
    reset_obj_fixture(obj_vram);
    set_obj(0, 2u << 10u, 0, 0);
    render_obj_line(g_unit[0], 0, 0, pixels.data(), 256, g_oam.data(),
                    g_palette.data(), g_view, coverage.data());
    if (!require(coverage_count(coverage) == 0)) return false;

    // Non-affine H/V flips use the same source geometry for coverage.
    reset_obj_fixture(obj_vram);
    set_4bpp_index(obj_vram, 0, 0, 1);
    set_obj(0, 2u << 10u, 0x1000u, 0);
    render_obj_line(g_unit[0], 0, 0, pixels.data(), 256, g_oam.data(),
                    g_palette.data(), g_view, coverage.data());
    if (!require(coverage[7] && coverage_count(coverage) == 1)) return false;
    reset_obj_fixture(obj_vram);
    set_4bpp_index(obj_vram, 0, 0, 1);
    set_obj(0, 2u << 10u, 0x2000u, 0);
    render_obj_line(g_unit[0], 0, 7, pixels.data(), 256, g_oam.data(),
                    g_palette.data(), g_view, coverage.data());
    if (!require(coverage[0] && coverage_count(coverage) == 1)) return false;

    // Affine identity, transformed, and double-size objects all retain
    // coverage semantics while ignoring the regular flip bits.
    reset_obj_fixture(obj_vram);
    set_4bpp_index(obj_vram, 0, 0, 1);
    set_obj(0, 0x0100u | (2u << 10u), 0, 0);
    write16(g_oam, 6, 0x0100u); write16(g_oam, 14, 0);
    write16(g_oam, 22, 0); write16(g_oam, 30, 0x0100u);
    render_obj_line(g_unit[0], 0, 0, pixels.data(), 256, g_oam.data(),
                    g_palette.data(), g_view, coverage.data());
    if (!require(coverage[0] && coverage_count(coverage) == 1)) return false;
    reset_obj_fixture(obj_vram);
    set_4bpp_index(obj_vram, 7, 0, 1);
    set_obj(0, 0x0100u | (2u << 10u), 0, 0);
    write16(g_oam, 6, 0xFF00u); write16(g_oam, 14, 0);
    write16(g_oam, 22, 0); write16(g_oam, 30, 0x0100u);
    render_obj_line(g_unit[0], 0, 0, pixels.data(), 256, g_oam.data(),
                    g_palette.data(), g_view, coverage.data());
    if (!require(coverage[1] && coverage_count(coverage) == 1)) return false;
    reset_obj_fixture(obj_vram);
    for (int x = 0; x < 8; ++x) set_4bpp_index(obj_vram, x, 0, 1);
    set_obj(0, 0x0300u | (2u << 10u), 0, 0);
    write16(g_oam, 6, 0x0100u); write16(g_oam, 14, 0);
    write16(g_oam, 22, 0); write16(g_oam, 30, 0x0100u);
    render_obj_line(g_unit[0], 0, 4, pixels.data(), 256, g_oam.data(),
                    g_palette.data(), g_view, coverage.data());
    if (!require(coverage[4] && coverage[11] && coverage_count(coverage) == 8))
        return false;

    // Screen clipping, signed 9-bit X wrap, and modulo-256 Y selection.
    reset_obj_fixture(obj_vram);
    for (int x = 0; x < 8; ++x) set_4bpp_index(obj_vram, x, 0, 1);
    set_obj(0, 2u << 10u, 0x01FCu, 0);
    render_obj_line(g_unit[0], 0, 0, pixels.data(), 256, g_oam.data(),
                    g_palette.data(), g_view, coverage.data());
    if (!require(coverage_count(coverage) == 4 && coverage[0] && coverage[3]))
        return false;
    reset_obj_fixture(obj_vram);
    for (int x = 0; x < 8; ++x) set_4bpp_index(obj_vram, x, 0, 1);
    set_obj(0, 2u << 10u, 0x01FFu, 0);
    render_obj_line(g_unit[0], 0, 0, pixels.data(), 256, g_oam.data(),
                    g_palette.data(), g_view, coverage.data());
    if (!require(coverage_count(coverage) == 7 && coverage[0] && coverage[6]))
        return false;
    reset_obj_fixture(obj_vram);
    // In 2D OBJ mapping row 8 comes from tile row 0x20, not byte row 8 of
    // tile zero. The scanline below wraps from Y=250 to source row 8.
    obj_vram[0x400] = 1;
    set_obj(0, 250u | (2u << 10u), 0x4000u, 0);  // 16x16 OBJ at Y=250.
    render_obj_line(g_unit[0], 0, 2, pixels.data(), 256, g_oam.data(),
                    g_palette.data(), g_view, coverage.data());
    if (!require(coverage[0] && coverage_count(coverage) == 1)) return false;

    // Coverage is a union; OAM priority never suppresses a mode-2 sprite.
    reset_obj_fixture(obj_vram);
    set_4bpp_index(obj_vram, 0, 0, 1);
    set_4bpp_index(obj_vram, 1, 0, 1);
    set_obj(0, 2u << 10u, 0, 3u << 10u);
    set_obj(1, 2u << 10u, 0, 0u << 10u);
    render_obj_line(g_unit[0], 0, 0, pixels.data(), 256, g_oam.data(),
                    g_palette.data(), g_view, coverage.data());
    return require(coverage[0] && coverage[1]);
}

}  // namespace

// DISPCAPCNT display capture writes back into guest-visible VRAM and bumps the
// texture generation the 3D engine reads, so capture lines must be rendered on
// the scheduler thread even when threaded scanline rendering is on. This pins
// both halves: the captured bytes and the framebuffers must be identical to
// the single-threaded path, and the classification counters must show the
// capture lines going inline while the non-capture lines go to a worker.
struct CaptureRun {
    std::array<uint8_t, 0x20000> bank{};
    std::array<uint32_t, 256 * 192> top{};
    std::array<uint32_t, 256 * 192> bottom{};
    uint64_t threaded_lines = 0;
    uint64_t inline_lines = 0;
    uint64_t staged_captures = 0;
};

void run_capture_frame(uint32_t capture_size, CaptureRun& out,
                       uint32_t source = 0, bool bg3d = false) {
    nds_gpu2d_reset();
    g_capture_bank.fill(0);
    g_palette.fill(0);
    g_oam.fill(0);
    g_view = {};
    g_lcdc_mapped = true;
    // A non-black backdrop so the composite the capture unit reads is not all
    // zero, and a distinguishable per-line 3D source.
    write16(g_palette, 0, 0x3DEFu);
    for (size_t i = 0; i < g_3d_line.size(); ++i)
        g_3d_line[i] = static_cast<uint32_t>((i * 0x00010203u) | 0x1F000000u);

    Unit& u = g_unit[0];
    u.dispcnt = 0x00010000u | (bg3d ? 0x108u : 0u);
    u.master_bright = 0;
    // Enable + size + source A = composite, dest bank 0, no offsets.
    u.capture = 0x80000000u | (capture_size << 20) | source;
    g_unit[1].dispcnt = 0x00010000u;

    nds_gpu2d_start_frame();
    for (int y = 0; y < 192; ++y) nds_gpu2d_render_scanline(y);

    NdsGpu2dProfile prof{};
    nds_gpu2d_profile(&prof);
    out.threaded_lines = prof.threaded_lines;
    out.inline_lines = prof.inline_lines;
    out.staged_captures = prof.staged_captures;
    out.bank = g_capture_bank;
    // Rasterization targets the back buffer; the front flip happens at the
    // frame wrap, which this fixture does not reach.
    std::copy_n(g_fb[g_front ^ 1][0].data(), 256 * 192, out.top.data());
    std::copy_n(g_fb[g_front ^ 1][1].data(), 256 * 192, out.bottom.data());
}

bool test_capture_uses_reference() {
    nds_gpu2d_set_threaded(false, 1);
    g_capture_reference_line.fill(0x1F00003Fu);
    g_capture_reference_override = true;
    bool ok = true;
    // Both composited engine-A source and direct 3D source must use the
    // portable pixels. Presentation's unrelated pattern must not leak in.
    for (uint32_t source : {0u, 1u << 24}) {
        CaptureRun run{};
        run_capture_frame(3, run, source, true);
        ok &= run.bank[0] == 0x1F && run.bank[1] == 0x80;
    }
    g_capture_reference_override = false;
    return ok;
}

bool test_capture_serializes_and_matches() {
    // size 3 = 256x192: every line captures.
    // size 0 = 128x128: lines 0..127 capture, 128..191 do not.
    for (const uint32_t size : {3u, 0u}) {
        CaptureRun single{};
        nds_gpu2d_set_threaded(false, 1);
        run_capture_frame(size, single);

        CaptureRun threaded{};
        nds_gpu2d_set_threaded(true, 2);
        run_capture_frame(size, threaded);
        nds_gpu2d_set_threaded(false, 1);

        std::fprintf(stderr,
            "[capture size %u] single inline=%llu threaded=%llu | "
            "threaded inline=%llu threaded=%llu | bank_eq=%d top_eq=%d "
            "bot_eq=%d nonzero=%d\n",
            size,
            (unsigned long long)single.inline_lines,
            (unsigned long long)single.threaded_lines,
            (unsigned long long)threaded.inline_lines,
            (unsigned long long)threaded.threaded_lines,
            (int)(single.bank == threaded.bank),
            (int)(single.top == threaded.top),
            (int)(single.bottom == threaded.bottom),
            (int)std::any_of(single.bank.begin(), single.bank.end(),
                             [](uint8_t v) { return v != 0u; }));
        std::fprintf(stderr,
            "[capture size %u] applied single=%llu threaded=%llu\n",
            size, (unsigned long long)single.staged_captures,
            (unsigned long long)threaded.staged_captures);
        if (!require(single.bank == threaded.bank)) return false;
        if (!require(single.top == threaded.top)) return false;
        if (!require(single.bottom == threaded.bottom)) return false;
        // The capture must actually have written something, or the comparison
        // is vacuous.
        if (!require(std::any_of(single.bank.begin(), single.bank.end(),
                                 [](uint8_t v) { return v != 0u; })))
            return false;
        // Single-threaded: every line inline, none threaded.
        if (!require(single.threaded_lines == 0u)) return false;
        if (!require(single.inline_lines == 192u)) return false;
        // Threaded: capture no longer forces a line inline. The pixels are
        // produced on a worker and only the VRAM write is applied by the
        // scheduler thread at the drain, so every line is threaded.
        if (!require(threaded.inline_lines == 0u)) return false;
        if (!require(threaded.threaded_lines == 192u)) return false;
        // And every capturing line must actually have had its write applied.
        const uint64_t expected_applied = size == 3u ? 192u : 128u;
        if (!require(threaded.staged_captures == expected_applied))
            return false;
        if (!require(single.staged_captures == expected_applied))
            return false;
    }
    return true;
}

// The adaptive (widened) presentation compositor runs its 192 lines on a band
// pool of helper threads. Every line's writes are indexed by y -- the
// destination row and the HD layer surfaces at (y * width + x) * 2 -- so any
// execution order must produce the identical frame. This pins that: the same
// scene composited with 0 helpers and with 3 must be byte-identical, in the
// presented surface AND in the HD layer surfaces the accelerated presenter
// consumes.
struct AdaptiveRun {
    std::vector<uint32_t> surface;
    std::vector<uint32_t> hd_top;
    std::vector<uint32_t> hd_below;
    uint16_t width = 0;
    bool hd_valid = false;
    uint64_t band_frames = 0;
    uint64_t serial_frames = 0;
    uint64_t helper_lines = 0;
};

void run_adaptive_frame(AdaptiveRun& out, uint16_t output_width = 448) {
    nds_gpu2d_reset();
    nds_gpu2d_profile_reset();
    g_lcdc_mapped = false;
    g_3d_output_width = output_width;
    g_3d_render_xpos = 0;
    g_3d_render_polygon_count = 4096;
    g_palette.fill(0);
    g_oam.fill(0);
    // Backdrop plus a text-BG palette so the HUD layer is not all transparent.
    write16(g_palette, 0, 0x3DEFu);
    for (size_t i = 1; i < 16; ++i)
        write16(g_palette, i * 2u, static_cast<uint16_t>(0x8000u | (i * 0x0421u)));
    // A 3D line with a mix of opaque, semi-transparent and fully transparent
    // pixels, so the layer resolution actually has something to resolve and
    // the skybox/black-run scan sees both cases.
    for (size_t i = 0; i < g_3d_line.size(); ++i) {
        const uint32_t alpha = (i % 7u == 0u) ? 0u : ((i % 5u) + 1u) * 6u;
        g_3d_line[i] = static_cast<uint32_t>((i * 0x00010203u) & 0x003F3F3Fu) |
                       (alpha << 24);
    }
    // Two visible OBJ sprites, so render_obj_line has real work per line.
    set_obj(0, 0x0020u, 0x4010u, 0x0200u);
    set_obj(1, 0x0060u, 0x40A0u, 0x0401u);

    Unit& u = g_unit[0];
    // Display mode 1 (composite), BG0 = 3D, BG0/BG1 enabled, OBJ enabled.
    u.dispcnt = 0x00010000u | 0x8u | 0x100u | 0x200u | 0x1000u;
    u.bgcnt[0] = 0;
    u.bgcnt[1] = 0x0001u;   // text BG, priority 1
    u.master_bright = 0;
    u.capture = 0;
    g_unit[1].dispcnt = 0x00010000u;
    if (g_scene_tweak) g_scene_tweak(u);

    nds_gpu2d_start_frame();
    for (int y = 0; y < 192; ++y) nds_gpu2d_render_scanline(y);
    nds_gpu2d_finish_frame();

    nds_gpu2d_set_hd_emit(true);
    nds_gpu2d_invalidate_hd_frame();
    uint16_t width = 0;
    const uint32_t* const fb = nds_gpu2d_adaptive_framebuffer(0, &width);
    out.width = width;
    out.surface.assign(fb, fb + static_cast<size_t>(width) * 192u);
    NdsGpu2dHdFrame hd{};
    out.hd_valid = nds_gpu2d_hd_frame_peek(&hd);
    if (out.hd_valid) {
        const size_t words = static_cast<size_t>(hd.width) * 192u * 2u;
        out.hd_top.assign(hd.top_pixels, hd.top_pixels + words);
        out.hd_below.assign(hd.below_pixels, hd.below_pixels + words);
    }
    NdsGpu2dProfile prof{};
    nds_gpu2d_profile(&prof);
    out.band_frames = prof.adaptive_band_frames;
    out.serial_frames = prof.adaptive_serial_frames;
    out.helper_lines = prof.adaptive_helper_lines;
    nds_gpu2d_set_hd_emit(false);
}

bool test_adaptive_hud_gap_composition() {
    std::array<uint8_t, 0x4000> background{};
    std::array<uint8_t, 0x4000> objects{};
    std::fill_n(background.begin(), 32, 0x11u);
    std::fill_n(objects.begin(), 32, 0x22u);
    g_scene_tweak = [&](Unit& u) {
        // Give the production decoder a real opaque tile and an independent
        // OBJ marker. The older generic fixture has unmapped BG VRAM.
        u.bgcnt[1] = 0x0100u;
        g_view = {};
        g_view.bg[0] = background.data();
        g_view.obj[1] = objects.data();
        write16(g_palette, 0x204u, 0x7C00u);
        // A lower-priority HUD panel crosses from the center band into the
        // left gap. Its visible pixels must survive higher-priority seam BGs.
        set_obj(2, 0x0020u, 0x8030u, 0x0A00u);
    };
    nds_gpu2d_set_adaptive_workers(0);
    nds_gpu2d_set_adaptive_center_max_polygons(0);
    nds_gpu2d_set_adaptive_hud_anchor(true, 128, false);
    AdaptiveRun original{};
    run_adaptive_frame(original, 384);
    nds_gpu2d_set_adaptive_hud_anchor(true, 128, true);
    AdaptiveRun filled{};
    run_adaptive_frame(filled, 384);
    const size_t marker = 32u * 384u + 112u;
    if (!require(original.surface[marker] == to_rgb32(rgb6(0x7C00u)))) return false;
    if (!require(original.surface[marker] == filled.surface[marker])) return false;
    bool changed_gap = false;
    for (size_t i = 0; i < original.surface.size(); ++i) {
        const int x = static_cast<int>(i % 384u);
        if (nds_gpu2d_adaptive_hud_x(x, 384, true, 128) >= 0) {
            if (!require(original.surface[i] == filled.surface[i])) return false;
        } else if (original.surface[i] != filled.surface[i]) {
            changed_gap = true;
        }
    }
    if (!require(changed_gap)) return false;
    nds_gpu2d_set_adaptive_hud_anchor(true, 128, false);
    AdaptiveRun native_original{};
    run_adaptive_frame(native_original, 256);
    nds_gpu2d_set_adaptive_hud_anchor(true, 128, true);
    AdaptiveRun native_filled{};
    run_adaptive_frame(native_filled, 256);
    nds_gpu2d_set_adaptive_hud_anchor(false, 64);
    g_scene_tweak = {};
    g_view = {};
    return require(native_original.surface == native_filled.surface);
}

bool test_adaptive_hud_gap_fill() {
    for (int width : {256, 320, 342, 384, 448}) {
        for (int center : {8, 64, 128, 256}) {
            for (int x = 0; x < width; ++x) {
                const int original = nds_gpu2d_adaptive_hud_x(x, width, true, center);
                const int filled = nds_gpu2d_adaptive_hud_x(x, width, true, center, true);
                if (!require(filled >= 0 && filled < 256)) return false;
                if (original >= 0 && !require(original == filled)) return false;
                if (width == 256 && !require(filled == x)) return false;
                if (!require(nds_gpu2d_adaptive_hud_x(x, width, false, center, true) ==
                             nds_gpu2d_adaptive_hud_x(x, width, false, center))) return false;
            }
        }
    }
    return require(nds_gpu2d_adaptive_hud_x(64, 384, true, 128) == -1) &&
           require(nds_gpu2d_adaptive_hud_x(64, 384, true, 128, true) == 63) &&
           require(nds_gpu2d_adaptive_hud_x(127, 384, true, 128, true) == 64) &&
           require(nds_gpu2d_adaptive_hud_x(256, 384, true, 128, true) == 191) &&
           require(nds_gpu2d_adaptive_hud_x(319, 384, true, 128, true) == 192);
}

// beads-lqa.63: a title-declared seam column per side fills each invented gap
// with one flat colour per row, and the old two-column stretch (two
// rectangles per side) is gone for such titles. Invalid declarations fall back.
bool test_adaptive_hud_gap_source_mapping() {
    for (int width : {256, 320, 384, 448}) {
        for (int x = 0; x < width; ++x) {
            const int band = nds_gpu2d_adaptive_hud_x(x, width, true, 128);
            const int side = nds_gpu2d_adaptive_hud_gap_side(x, width, true, 128);
            const int fill = nds_gpu2d_adaptive_hud_x(x, width, true, 128, true, 62, 193);
            if (!require((band < 0) == (side >= 0))) return false;
            if (band >= 0 && !require(fill == band)) return false;
            if (side == 0 && !require(fill == 62)) return false;
            if (side == 1 && !require(fill == 193)) return false;
            if (!require(nds_gpu2d_adaptive_hud_gap_side(x, width, false, 128) == -1))
                return false;
        }
    }
    // Old behaviour: the left gap's inner half sampled the centered band's
    // first column (64) and the right gap's outer half the right band's 192.
    if (!require(nds_gpu2d_adaptive_hud_x(127, 448, true, 128, true) == 64) ||
        !require(nds_gpu2d_adaptive_hud_x(127, 448, true, 128, true, 62, 193) == 62) ||
        !require(nds_gpu2d_adaptive_hud_x(340, 448, true, 128, true, 62, 193) == 193))
        return false;
    // A source outside its outer band is not a continuation of that band.
    if (!require(!nds_gpu2d_adaptive_hud_gap_source_valid(0, 64, 128)) ||
        !require(!nds_gpu2d_adaptive_hud_gap_source_valid(1, 191, 128)) ||
        !require(nds_gpu2d_adaptive_hud_gap_source_valid(0, 63, 128)) ||
        !require(nds_gpu2d_adaptive_hud_gap_source_valid(1, 192, 128)) ||
        !require(nds_gpu2d_adaptive_hud_x(127, 448, true, 128, true, 64, 191) == 64) ||
        !require(nds_gpu2d_adaptive_hud_x(100, 448, true, 128, true, 64, 191) == 63))
        return false;
    return true;
}

// HUD sway fixture: BG1 is a 512x256 text map whose 8-pixel tile columns use
// distinct palette entries, scrolled like MPH's helmet layer (HOFS 128 at rest).
struct SwayRun {
    AdaptiveRun cpu;
    std::vector<uint32_t> survivor;  // wide_layers, 4 words per pixel
};

void run_sway_frame(SwayRun& out, uint16_t hofs, const NdsGpu2dHudGap& gap,
                    bool fill) {
    static std::array<uint8_t, 0x4000> bg_vram{};
    bg_vram.fill(0);
    for (int t = 1; t < 16; ++t)
        std::fill_n(bg_vram.begin() + t * 32, 32, static_cast<uint8_t>(t | (t << 4)));
    for (int row = 0; row < 32; ++row)
        for (int col = 0; col < 64; ++col) {
            const uint16_t tile = static_cast<uint16_t>(1 + col % 15);
            const size_t at = 0x1000u + (col / 32) * 0x800u + row * 64u + (col % 32) * 2u;
            bg_vram[at] = static_cast<uint8_t>(tile);
            bg_vram[at + 1] = static_cast<uint8_t>(tile >> 8);
        }
    auto scene = [&](Unit& u) {
        g_view = {};
        g_view.bg[0] = bg_vram.data();
        u.bgcnt[1] = 0x4201u;  // 512x256, map base 0x1000, priority 1
        u.bgx[1] = hofs;
        u.bgy[1] = 0;
        // Keep the OBJ fixture out of the seam rows under test.
        g_oam.fill(0);
        for (unsigned n = 0; n < 128; ++n) set_obj(n, 0x0200u, 0, 0);
    };
    g_scene_tweak = scene;
    nds_gpu2d_set_adaptive_workers(0);
    nds_gpu2d_set_adaptive_center_max_polygons(0);
    nds_gpu2d_set_adaptive_hud_anchor(true, 128, fill);
    nds_gpu2d_set_adaptive_hud_gap(gap);
    run_adaptive_frame(out.cpu, 448);

    // The survivor transport must agree with the CPU composite in the gaps.
    namespace s = nds_survivors;
    nds_gpu2d_reset();
    g_test_powercontrol = 0x8202;
    g_3d_output_width = 448;
    g_3d_render_xpos = 0;
    g_3d_visible = true;
    Unit& u = g_unit[0];
    u.dispcnt = 0x00010000u | 0x8u | 0x100u | 0x200u | 0x1000u;
    u.bgcnt[0] = 0;
    scene(u);
    g_adaptive_center_native = false;
    g_adaptive_skybox_fill = false;
    nds_gpu2d_set_survivor_widths(448, 448);
    nds_gpu2d_set_survivors(true);
    nds_gpu2d_set_threaded(true, 2);
    nds_gpu2d_start_frame();
    for (int y = 0; y < 192; ++y) nds_gpu2d_render_scanline(y);
    nds_gpu2d_vblank();
    nds_gpu2d_start_frame();
    nds_gpu2d_finish_frame();
    const auto* frame = nds_gpu2d_survivor_current();
    out.survivor.clear();
    if (frame) out.survivor.assign(frame->wide_layers.begin(), frame->wide_layers.end());
    nds_gpu2d_set_survivors(false);
    nds_gpu2d_set_threaded(false, 1);
    g_scene_tweak = {};
    g_test_powercontrol = 0x8002;
    g_3d_output_width = 256;
}

uint32_t palette_rgb6(int index) {
    return rgb6(static_cast<uint16_t>((index * 0x0421u) & 0x7FFFu));
}

// beads-lqa.63: MPH sways its helmet/visor BGs through BGxHOFS (up to +-8
// px) while aiming. The gap filler sampled the live seam columns, so
// different frame art slid under the stretched rectangles and they changed
// colour. A declared reference scroll pins the flat filler to one art column
// while the authored bands still sway, identically in the CPU composite, its
// HD layer surfaces and the survivor transport.
bool test_adaptive_hud_gap_ignores_hud_sway() {
    NdsGpu2dHudGap pinned{};
    pinned.source[0] = 62;
    pinned.source[1] = 193;
    pinned.scroll_x[1] = 128;
    NdsGpu2dHudGap live = pinned;
    live.scroll_x[1] = -1;
    const int width = 448, y = 40;
    auto at = [&](int x) { return static_cast<size_t>(y) * width + x; };
    // Art column 62+128=190 -> tile column 23 -> entry 9; 193+128=321 ->
    // tile column 40 -> entry 11, whatever the live HOFS is.
    const uint32_t left = palette_rgb6(9), right = palette_rgb6(11);
    SwayRun rest{};
    run_sway_frame(rest, 128, pinned, true);
    if (!require(rest.cpu.hd_valid && rest.cpu.width == width)) return false;
    if (!require(rest.survivor.size() >= static_cast<size_t>(192) * nds_survivors::MaxWidth * 4u))
        return false;
    for (uint16_t hofs : {128, 132, 120, 136}) {
        SwayRun swayed{};
        run_sway_frame(swayed, hofs, pinned, true);
        for (int x = 0; x < width; ++x) {
            const int side = nds_gpu2d_adaptive_hud_gap_side(x, width, true, 128);
            const size_t hd = at(x) * 2u;
            const size_t sv = (static_cast<size_t>(y) * nds_survivors::MaxWidth + x) * 4u;
            if (side < 0) continue;
            const uint32_t expected = side ? right : left;
            if (!require(swayed.cpu.hd_top[hd] == expected)) return false;
            if (!require(swayed.cpu.surface[at(x)] == rest.cpu.surface[at(x)])) return false;
            if (!require(swayed.survivor[sv] == expected)) return false;
            if (!require(swayed.survivor[sv + 2] == swayed.cpu.hd_below[hd])) return false;
        }
        // The authored band itself still sways with the guest scroll.
        if (hofs != 128 && !require(swayed.cpu.hd_top[at(60) * 2u] != rest.cpu.hd_top[at(60) * 2u]))
            return false;
    }
    // beads-lqa.71: a layer scrolled away from its rest position shows other
    // art (MPH's dialogs use the helmet layer at HOFS 0). Its gaps continue
    // the column on screen, not the one at the rest scroll.
    if (!require(nds_gpu2d_adaptive_hud_gap_at_rest(0, 508, 8)) ||
        !require(!nds_gpu2d_adaptive_hud_gap_at_rest(0, 503, 8)) ||
        !require(!nds_gpu2d_adaptive_hud_gap_at_rest(128, 137, 8)) ||
        !require(!nds_gpu2d_adaptive_hud_gap_at_rest(-1, 511, 8)))
        return false;
    for (uint16_t hofs : {0, 145, 264}) {
        SwayRun away{};
        run_sway_frame(away, hofs, pinned, true);
        for (int x = 0; x < width; ++x) {
            const int side = nds_gpu2d_adaptive_hud_gap_side(x, width, true, 128);
            if (side < 0) continue;
            const uint32_t expected = palette_rgb6(
                1 + (((side ? 193 : 62) + hofs) & 0x1FF) / 8 % 15);
            if (!require(expected != (side ? right : left))) return false;
            if (!require(away.cpu.hd_top[at(x) * 2u] == expected)) return false;
            if (!require(away.survivor[(static_cast<size_t>(y) * nds_survivors::MaxWidth + x) * 4u] == expected))
                return false;
        }
    }
    // Old behaviour (live scroll): the filler colour follows the sway.
    SwayRun live_rest{}, live_swayed{};
    run_sway_frame(live_rest, 128, live, true);
    run_sway_frame(live_swayed, 132, live, true);
    if (!require(live_rest.cpu.hd_top[at(100) * 2u] == left)) return false;
    if (!require(live_swayed.cpu.hd_top[at(100) * 2u] != left)) return false;
    // Old behaviour (no declared source): two different rectangles per side.
    SwayRun stretch{};
    run_sway_frame(stretch, 128, NdsGpu2dHudGap{}, true);
    if (!require(stretch.cpu.hd_top[at(70) * 2u] != stretch.cpu.hd_top[at(150) * 2u]))
        return false;
    // Without gap fill the declaration is inert: gaps keep their 3D/backdrop.
    SwayRun unfilled{};
    run_sway_frame(unfilled, 128, pinned, false);
    if (!require(unfilled.cpu.hd_top[at(100) * 2u] != left)) return false;
    nds_gpu2d_set_adaptive_hud_gap(NdsGpu2dHudGap{});
    nds_gpu2d_set_adaptive_hud_anchor(false, 64);
    g_view = {};
    std::puts("[hud gap sway] declared seam columns stay flat and static under HOFS sway in CPU, HD and survivor paths");
    return true;
}

bool test_fixed_16_9_composition() {
    nds_gpu2d_set_adaptive_workers(0);
    nds_gpu2d_set_adaptive_center_max_polygons(0);
    g_scene_tweak = [](Unit& u) {
        // Only the actual 3D plane: distinct opaque colors in the new margins
        // detect cropping, edge replication and a native-width fallback.
        u.dispcnt = 0x00010108u;
        for (size_t x = 0; x < g_3d_line.size(); ++x)
            g_3d_line[x] = 0x1F000000u | ((x & 63u) << 16) |
                           (((x >> 2) & 63u) << 8) | ((x >> 4) & 63u);
    };
    AdaptiveRun fixed{};
    run_adaptive_frame(fixed, 342);
    g_scene_tweak = nullptr;
    if (!require(fixed.width == 342 && fixed.hd_valid)) return false;
    if (!require(fixed.surface.size() == 342u * 192u &&
                 fixed.hd_top.size() == 342u * 192u * 2u)) return false;
    for (int x : {0, 42, 43, 170, 298, 299, 341})
        if (!require(fixed.surface[96u * 342u + x] ==
                     to_rgb32(g_3d_line[x]))) return false;
    return true;
}

bool test_adaptive_window_x() {
    // HUD-sourced columns keep their native coordinate; margins clamp to the
    // nearest native edge column instead of wrapping through uint8_t.
    constexpr int extra = (448 - 256) / 2;
    return require(nds_gpu2d_adaptive_window_x(100, extra, 4) == 4) &&
           require(nds_gpu2d_adaptive_window_x(0, extra, -1) == 0) &&
           require(nds_gpu2d_adaptive_window_x(95, extra, -1) == 0) &&
           require(nds_gpu2d_adaptive_window_x(96, extra, -1) == 0) &&
           require(nds_gpu2d_adaptive_window_x(200, extra, -1) == 104) &&
           require(nds_gpu2d_adaptive_window_x(351, extra, -1) == 255) &&
           require(nds_gpu2d_adaptive_window_x(352, extra, -1) == 255) &&
           require(nds_gpu2d_adaptive_window_x(447, extra, -1) == 255);
}

bool test_adaptive_low_polygon_perspective_stays_wide() {
    nds_gpu2d_set_adaptive_workers(0);
    nds_gpu2d_set_adaptive_center_max_polygons(64);

    AdaptiveRun orthographic{};
    g_scene_tweak = [](Unit&) {
        g_3d_render_polygon_count = 31;
        g_3d_projection_has_perspective = false;
    };
    run_adaptive_frame(orthographic);
    NdsGpu2dProfile orthographic_prof{};
    nds_gpu2d_profile(&orthographic_prof);

    AdaptiveRun perspective{};
    g_scene_tweak = [](Unit&) {
        g_3d_render_polygon_count = 31;
        g_3d_projection_has_perspective = true;
    };
    run_adaptive_frame(perspective);
    NdsGpu2dProfile perspective_prof{};
    nds_gpu2d_profile(&perspective_prof);

    g_scene_tweak = nullptr;
    nds_gpu2d_set_adaptive_center_max_polygons(0);
    g_3d_render_polygon_count = 0;
    g_3d_projection_has_perspective = false;

    return require(orthographic.width == 448) &&
           require(orthographic_prof.adaptive_fallback_frames
                   [NDS_GPU2D_ADAPTIVE_LOW_POLYGON] == 1u) &&
           require(perspective.width == 448) &&
           require(perspective_prof.adaptive_fallback_frames
                   [NDS_GPU2D_ADAPTIVE_WIDE] == 1u) &&
           require(perspective_prof.adaptive_fallback_frames
                   [NDS_GPU2D_ADAPTIVE_LOW_POLYGON] == 0u);
}

// Mario Kart DS races with Win0/Win1/OBJ-window enabled on every frame
// (DISPCNT 0x0001F108, WININ 0x3F3F, WINOUT 0x322F): the OBJ window is the
// item-box hole whose mask drops BG0/3D. Such a scene must still be
// composited at the adaptive width -- with the OBJ window honoured per pixel
// -- including the per-pixel BG0 mask on its HD surfaces.
bool test_adaptive_windowed_scene_composites_wide() {
    static std::array<uint8_t, 0x4000> obj_vram{};
    obj_vram.fill(0);
    for (int x = 0; x < 8; ++x)
        for (int y = 0; y < 8; ++y) set_4bpp_index(obj_vram, x, y, 1);
    nds_gpu2d_set_adaptive_workers(0);

    AdaptiveRun plain{};
    g_scene_tweak = [](Unit&) { g_view.obj[0] = obj_vram.data(); };
    run_adaptive_frame(plain);
    g_scene_tweak = nullptr;

    auto windowed = [&](uint8_t obj_mask, AdaptiveRun& out,
                        NdsGpu2dProfile& prof) {
        g_scene_tweak = [obj_mask](Unit& u) {
            g_view.obj[0] = obj_vram.data();
            u.dispcnt |= NDS_GPU2D_DISPCNT_WINDOW_ENABLE_MASK;
            u.win[8] = 0x3Fu;   // WININ  window 0: everything
            u.win[9] = 0x3Fu;   //        window 1: everything
            u.win[10] = 0x2Fu;  // WINOUT outside: BG0-3 + effects
            u.win[11] = obj_mask;  // OBJ window
            // Rectangles left empty: only the OBJ window is reachable. An
            // 8x8 OBJ-window sprite at native (16, 32) -> wide x 112..119.
            set_obj(2, 0x0020u | (2u << 10u), 0x0010u, 0x0000u);
        };
        run_adaptive_frame(out);
        nds_gpu2d_profile(&prof);
        g_scene_tweak = nullptr;
    };

    constexpr int extra = (448 - 256) / 2;
    AdaptiveRun mkds{};
    NdsGpu2dProfile mkds_prof{};
    windowed(0x32u, mkds, mkds_prof);
    if (!require(plain.width == 448) || !require(mkds.width == 448))
        return false;
    // Composited wide, not centred: the frame counter says so and the 3D
    // margins carry the same content as the unwindowed reference.
    if (!require(mkds_prof.adaptive_fallback_frames[NDS_GPU2D_ADAPTIVE_WIDE] ==
                 1u))
        return false;
    for (int y : {8, 100, 180}) {
        for (int x : {0, 10, extra - 1, extra + 256, 440, 447}) {
            const size_t i = static_cast<size_t>(y) * 448u + x;
            if (!require(mkds.surface[i] == plain.surface[i])) return false;
            if (!require(mkds.surface[i] != 0xFF000000u)) return false;
        }
    }
    // Inside the OBJ window the mask 0x32 removes BG0/3D, so the pixel
    // differs from the reference wherever the 3D layer is opaque there.
    bool masked = false;
    for (int y = 32; y < 40; ++y) {
        for (int x = extra + 16; x < extra + 24; ++x) {
            const size_t i = static_cast<size_t>(y) * 448u + x;
            if (((g_3d_line[x] >> 24) & 0x1Fu) != 0u &&
                mkds.surface[i] != plain.surface[i])
                masked = true;
        }
    }
    if (!require(masked)) return false;
    // Outside the sprite the same rows match the reference exactly.
    for (int y = 32; y < 40; ++y) {
        const size_t i = static_cast<size_t>(y) * 448u + extra + 40;
        if (!require(mkds.surface[i] == plain.surface[i])) return false;
    }
    // HD retains the BG0-less mask rather than downgrading the whole scene.
    if (!require(plain.hd_valid) || !require(mkds.hd_valid)) return false;
    const size_t inside = (32u * 448u + extra + 16u) * 2u + 1u;
    const size_t outside = (32u * 448u + extra + 40u) * 2u + 1u;
    if (!require((mkds.hd_top[inside] & 64u) != 0u) ||
        !require((mkds.hd_top[outside] & 64u) == 0u)) return false;
    AdaptiveRun hd_ok{};
    NdsGpu2dProfile hd_prof{};
    windowed(0x33u, hd_ok, hd_prof);
    return require(hd_ok.width == 448) && require(hd_ok.hd_valid) &&
           require(hd_prof.adaptive_fallback_frames[NDS_GPU2D_ADAPTIVE_WIDE] ==
                   1u);
}

bool test_native_aspect_hd_keeps_native_fallback() {
    AdaptiveRun native{};
    run_adaptive_frame(native, 256);
    if (!require(native.width == 256u) || !require(native.hd_valid)) return false;
    const uint32_t* fb = nds_gpu2d_framebuffer(0);
    if (!require(std::equal(native.surface.begin(), native.surface.end(), fb))) return false;
    // Rebuild the actual HD descriptors with no snapshot to borrow. The old
    // path read 192 native 3D lines and overwrote this discarded RGB surface;
    // neither is needed because success uses HD metadata and failure uses fb.
    constexpr uint32_t poison = 0xD3A596C7u;
    std::fill(g_adaptive_frame[0].begin(), g_adaptive_frame[0].end(), poison);
    g_wide_3d_width[g_front] = 0;
    g_wide_line_reads = 0;
    nds_gpu2d_set_hd_emit(true);
    uint16_t prepared_width = 0;
    const uint32_t* prepared = nds_gpu2d_adaptive_framebuffer(0, &prepared_width);
    NdsGpu2dHdFrame hd{};
    if (!require(prepared == fb) || !require(prepared_width == 256u) ||
        !require(nds_gpu2d_hd_frame_peek(&hd)) ||
        !require(g_wide_line_reads == 0u) ||
        !require(std::all_of(g_adaptive_frame[0].begin(),
                             g_adaptive_frame[0].begin() + 256u * 192u,
                             [](uint32_t word) { return word == poison; })) ||
        !require(std::equal(native.hd_top.begin(), native.hd_top.end(), hd.top_pixels)) ||
        !require(std::equal(native.hd_below.begin(), native.hd_below.end(), hd.below_pixels)) ||
        !require(std::equal(native.surface.begin(), native.surface.end(), fb))) {
        std::fprintf(stderr,
            "[native HD metadata-only] discarded completion contract failed: "
            "width=%u extra_3d_reads=%llu\n",
            prepared_width, (unsigned long long)g_wide_line_reads);
        return false;
    }
    std::puts("[native HD metadata-only] same survivor layers and canonical "
              "fallback; no discarded RGB writes or extra 3D line reads");
    nds_gpu2d_set_hd_emit(false);
    // With HD disabled, the ordinary native-aspect call remains a no-op.
    uint16_t width = 0;
    return require(nds_gpu2d_adaptive_framebuffer(0, &width) == fb) &&
           require(width == 256u);
}

bool test_adaptive_helpers_match_serial() {
    AdaptiveRun serial{};
    nds_gpu2d_set_adaptive_workers(0);
    run_adaptive_frame(serial);

    // Composited repeatedly rather than once. This fixture's frame is small
    // enough that the calling thread can drain all 192 lines before a helper
    // wakes from its condition-variable wait, so a single frame is not a
    // reliable witness that the helpers ran -- and a test that asserts they
    // did on one frame is just flaky. Repeating exercises many different
    // interleavings and gives the pool time to participate at all: every
    // frame must equal the serial reference, and the helpers must have taken
    // lines somewhere across the run.
    constexpr int kFrames = 24;
    uint64_t helper_lines = 0;
    uint64_t band_frames = 0;
    uint64_t serial_frames = 0;
    int mismatched = 0;
    AdaptiveRun threaded{};
    nds_gpu2d_set_adaptive_workers(3);
    for (int i = 0; i < kFrames; ++i) {
        run_adaptive_frame(threaded);
        helper_lines += threaded.helper_lines;
        band_frames += threaded.band_frames;
        serial_frames += threaded.serial_frames;
        if (threaded.surface != serial.surface ||
            threaded.hd_top != serial.hd_top ||
            threaded.hd_below != serial.hd_below ||
            threaded.width != serial.width ||
            threaded.hd_valid != serial.hd_valid)
            ++mismatched;
    }
    nds_gpu2d_set_adaptive_workers(0);

    std::fprintf(stderr,
        "[adaptive] width=%u hd=%d | %d of %d threaded frames differed from "
        "the serial reference\n",
        serial.width, (int)serial.hd_valid, mismatched, kFrames);
    std::fprintf(stderr,
        "[adaptive] serial band=%llu serial_frames=%llu helper_lines=%llu | "
        "threaded band=%llu serial_frames=%llu helper_lines=%llu of %d\n",
        (unsigned long long)serial.band_frames,
        (unsigned long long)serial.serial_frames,
        (unsigned long long)serial.helper_lines,
        (unsigned long long)band_frames,
        (unsigned long long)serial_frames,
        (unsigned long long)helper_lines, kFrames * 192);

    // The scene must be the widened, HD-emitting one, or the comparison is
    // vacuous.
    if (!require(serial.width == 448u)) return false;
    if (!require(serial.hd_valid)) return false;
    // ... and it must not be a flat fill.
    if (!require(std::adjacent_find(serial.surface.begin(),
                                    serial.surface.end(),
                                    std::not_equal_to<uint32_t>()) !=
                 serial.surface.end()))
        return false;
    // With no helpers every line runs on the calling thread.
    if (!require(serial.helper_lines == 0u)) return false;
    if (!require(serial.serial_frames == 1u)) return false;
    // With helpers the band path must be the one taken, and the helpers must
    // have executed lines.
    if (!require(band_frames == static_cast<uint64_t>(kFrames))) return false;
    if (!require(serial_frames == 0u)) return false;
    if (!require(helper_lines > 0u)) return false;
    // The whole point.
    if (!require(mismatched == 0)) return false;
    return true;
}

// Minimal device implementations required by the production renderer object.
uint16_t nds_powercontrol9() { return g_test_powercontrol; }
uint64_t nds_io_display_frame() { return 0; }
uint16_t nds_io_vcount() { return 0; }
void nds_gpu3d_sync_display_frame() {
    ++g_display_sync_requests;g_capture_copy_pending=false;
}
const uint8_t* nds_vram_renderer_palette(int) { return g_palette.data(); }
const uint8_t* nds_vram_renderer_oam(int) { return g_oam.data(); }
const NdsVramRendererView* nds_vram_renderer_view(int) { return &g_view; }
uint32_t nds_vram_read_bg(int, uint32_t, uint32_t) { return 0; }
uint32_t nds_vram_read_obj(int, uint32_t, uint32_t) { return 0; }
uint32_t nds_vram_read_bg_extpal(int, uint32_t, uint32_t) { return 0; }
uint32_t nds_vram_read_obj_extpal(int, uint32_t, uint32_t) { return 0; }
bool nds_vram_lcdc_mapped(unsigned) { return g_lcdc_mapped; }
uint8_t* nds_vram_bank_data(unsigned) { return g_capture_bank.data(); }
void nds_vram_note_capture_write() {}
uint32_t nds_video_read(int, uint32_t, uint32_t) { return 0; }
const uint32_t* nds_gpu3d_line(int) { ++g_native_line_reads; return g_3d_line.data(); }
const uint32_t* nds_gpu3d_capture_line(int) {
    g_capture_saw_stale_copy|=g_capture_copy_pending;
    ++g_capture_line_reads;
    return g_capture_reference_override ? g_capture_reference_line.data() : g_3d_line.data();
}
uint16_t nds_gpu3d_output_width() { return g_3d_output_width; }
const uint32_t* nds_gpu3d_wide_line(int) {
    ++g_wide_line_reads;
    return g_3d_line.data();
}
const uint32_t* nds_gpu3d_wide_attr_line(int) { ++g_attribute_line_reads; return g_3d_line.data(); }
bool nds_gpu3d_display_visible() { return g_3d_visible; }
uint16_t nds_gpu3d_render_xpos() { return g_3d_render_xpos; }
uint32_t nds_gpu3d_render_polygon_count() { return g_3d_render_polygon_count; }
bool nds_gpu3d_projection_has_perspective() {
    return g_3d_projection_has_perspective;
}
bool nds_title_patches_mph_adaptive_centered_native() { return false; }
void nds_gpu3d_set_render_xpos(uint16_t) {}

bool test_direct_window_scanline_latch() {
    std::array<uint8_t,0x4000> obj_vram{};
    reset_obj_fixture(obj_vram);
    g_unit[0].dispcnt=0x0001F108u;
    g_unit[0].win[8]=g_unit[0].win[9]=0x3F;
    g_unit[0].win[10]=0x2F;g_unit[0].win[11]=0x32;
    g_direct_windows_enabled=true;g_direct_present_enabled=true;
    g_3d_output_width=448;g_3d_render_xpos=0;
    g_adaptive_skybox_fill=false;g_direct_force_cpu_frames=0;
    if(!require(direct_scene_class()==NDS_GPU2D_DIRECT_SUPPORTED))return false;
    nds_gpu2d_start_frame();
    LineJob line{};latch_line(0,line);
    // Mutating live registers after the latch must not change this job.
    g_unit[0].win[10]=0x3F;g_unit[0].bldcnt=0x1234;
    render_direct_window_line(line);
    if(!require((line.direct_pixels[100]>>24)==0u))return false;
    if(!require((line.direct_params[1]&65535u)==0u))return false;
    latch_line(1,line);render_direct_window_line(line);
    if(!require((line.direct_params[1]&65535u)==0x1234u))return false;
    const uint32_t* completed=g_direct_current_frame.raster_params;
    nds_gpu2d_start_frame();
    NdsGpu2dDirectFrame a{},b{};
    if(!require(nds_gpu2d_direct_frame(&a)&&nds_gpu2d_direct_frame(&b)))return false;
    if(!require(a.raster_params==completed&&a.raster_params==b.raster_params))return false;
    const uint32_t old_params=a.raster_params[5];
    g_unit[0].bldcnt=0x2345;latch_line(1,line);render_direct_window_line(line);
    if(!require(a.raster_params[5]==old_params&&line.direct_params[1]!=old_params))return false;
    // Capture keeps the original CPU/readback eligibility.
    g_unit[0].capture=0x80000000u;
    if(!require(direct_scene_class()==NDS_GPU2D_DIRECT_CAPTURE))return false;
    NdsGpu2dSaveState state{};gpu2d_savestate_export(&state);
    std::string error;if(!require(gpu2d_savestate_import(state,&error)))return false;
    if(!require(!nds_gpu2d_direct_present_frame_active()&&g_direct_force_cpu_frames>0))return false;
    g_direct_windows_enabled=false;g_direct_present_enabled=false;
    g_3d_output_width=256;g_unit={};
    return true;
}

#ifndef NDS_GPU2D_REFERENCE_ONLY
bool test_direct_window_late_fallback() {
    std::array<uint8_t,0x4000> obj_vram{};
    reset_obj_fixture(obj_vram);
    g_unit[0].dispcnt = 0x00010108u;
    g_unit[1].dispcnt = 0x00010000u;
    g_direct_windows_enabled = g_direct_present_enabled = true;
    g_3d_output_width = 448;
    g_adaptive_skybox_fill = false;
    g_direct_force_cpu_frames = 0;
    g_3d_line.fill(0x1F072513u);
    nds_gpu2d_start_frame();
    if (!require(g_direct_frame_active)) return false;
    const uint64_t sync_before = g_display_sync_requests;
    LineJob line{};
    LineScratch scratch{};
    auto check_fallback = [&](int y) {
        latch_line(y, line);
        if (!require(line.direct_fallback && line.engine_active[0])) return false;
        render_line_job(line, scratch);
        if (!require(line.direct_params[3] == 0x80000000u)) return false;
        if (!require(line.direct_pixels[0] == 0xFF000000u)) return false;
        return require(std::equal(line.direct_pixels + 96,
            line.direct_pixels + 96 + 256,
            g_fb[line.buffer][0].data() + y * 256));
    };
    // A new background cannot silently disappear from an admitted frame.
    g_unit[0].dispcnt |= 0x200u;
    if (!check_fallback(40)) return false;
    // A route change must copy engine B, now occupying the top LCD.
    g_test_powercontrol = 0x0002u;
    g_unit[1].dispcnt |= 0x80u;
    if (!check_fallback(41)) return false;
    if (!require(line.direct_pixels[96] == 0xFFFFFFFFu)) return false;
    g_test_powercontrol = 0x8002u;
    g_unit[0].dispcnt &= ~0x200u;
    // A capture enabled after frame-start still latches and uses the CPU path.
    g_unit[0].capture = 0x80000000u;
    if (!check_fallback(0) || !require(line.cap)) return false;
    if (!require(g_display_sync_requests == sync_before + 3)) return false;
    g_unit[0].capture = 0;
    g_unit[0].capture_latch = false;
    latch_line(42, line);
    if (!require(!line.direct_fallback && !line.engine_active[0])) return false;
    render_line_job(line, scratch);
    if (!require((line.direct_params[3] & 0x80000000u) == 0u)) return false;
    g_direct_windows_enabled = g_direct_present_enabled = false;
    g_3d_output_width = 256;
    g_unit = {};
    return true;
}

bool test_survivor_line_ownership() {
    namespace s=nds_survivors;
    nds_gpu2d_reset();
    std::array<uint8_t,0x4000> obj_vram{},bg_vram{};
    reset_obj_fixture(obj_vram);
    std::fill_n(obj_vram.data(),32,0x11);std::fill_n(bg_vram.data(),32,0x11);
    g_view.bg[0]=bg_vram.data();
    write16(g_palette,0,0x7C00);write16(g_palette,2,0x03E0);write16(g_palette,0x202,0x001F);
    set_obj(0,0,10,0);
    g_unit[0].dispcnt=0x00013308u;g_unit[0].bgcnt[1]=1u<<8;
    g_unit[0].win[0]=16;g_unit[0].win[1]=8;g_unit[0].win[4]=192;g_unit[0].win[5]=0;
    g_unit[0].win[8]=0x32;g_unit[0].win[10]=0x3F;
    g_test_powercontrol=0x8202;g_3d_output_width=448;g_3d_render_xpos=0;g_3d_visible=true;
    g_adaptive_hud_anchor=true;g_adaptive_hud_center_width=64;g_adaptive_hud_gap_fill=false;
    g_adaptive_center_native=false;g_adaptive_center_max_polygons=0;g_adaptive_skybox_fill=true;
    nds_gpu2d_set_survivor_widths(448,448);nds_gpu2d_set_survivors(true);
    nds_gpu2d_set_threaded(true,2);nds_gpu2d_start_frame();
    const auto native_reads=g_native_line_reads,wide_reads=g_wide_line_reads,attr_reads=g_attribute_line_reads;
    const auto ordinary_syncs=g_display_sync_requests;
    nds_gpu2d_render_scanline(0);
    g_test_powercontrol=0x0202;g_unit[0].bldcnt=0x0841;g_unit[0].eva=7;g_unit[0].evb=9;
    g_unit[0].master_bright=0x4003;g_3d_render_xpos=5;g_3d_visible=false;
    nds_gpu2d_render_scanline(1);
    g_3d_render_xpos=0;g_3d_visible=true;
    for(int y=2;y<192;++y)nds_gpu2d_render_scanline(y);
    nds_gpu2d_vblank();
    const auto* pending=nds_gpu2d_survivor_pending();
    if(!require(pending&&pending->lines==192&&!pending->capture&&nds_gpu2d_jobs_outstanding.load()!=0))return false;
    if(!require(nds_gpu2d_survivor_pending()==pending&&nds_gpu2d_jobs_outstanding.load()!=0))return false;
    if(!require(pending->row(0)[s::Screen]==0&&pending->row(1)[s::Screen]==1&&pending->needs_gpu[0]&&pending->needs_gpu[1]))return false;
    if(!require(pending->row(0)[s::MasterBright]==0&&pending->row(1)[s::MasterBright]==0x4003&&pending->row(1)[s::RenderX]==5))return false;
    if(!require((pending->row(0)[s::Flags]&s::SkyboxFill)&&!(pending->row(0)[s::Flags]&s::CenterNative)&&
                (pending->row(1)[s::Flags]&s::CenterNative)&&!(pending->row(1)[s::Flags]&(s::Visible3D|s::SkyboxFill))))return false;
    const uint64_t identity=pending->identity;
    // Actual IO calls StartFrame before FinishFrame at the 263->0 boundary.
    nds_gpu2d_start_frame();nds_gpu2d_finish_frame();
    const auto* current=nds_gpu2d_survivor_current();
    if(!require(current==pending&&current->identity==identity&&nds_gpu2d_jobs_outstanding.load()==0))return false;
    const auto* native=current->native_layers.data()+10*4;
    const auto* wide=current->wide_layers.data()+10*4;
    if(!require(native[0]==rgb6(0x001F)&&native[2]==rgb6(0x03E0)&&native[0]==wide[0]&&(native[1]&0xC0u)==0xC0u))return false;
    // The anchored OBJ stays at x10; cropping x106 from wide would lose it.
    if(!require(current->wide_layers[(96+10)*4]!=native[0]))return false;
    if(!require(current->native_base[0]==g_fb[current->buffer][0].data()&&current->native_base[1]==g_fb[current->buffer][1].data()))return false;
    if(!require(g_native_line_reads==native_reads&&g_wide_line_reads==wide_reads&&g_attribute_line_reads==attr_reads))return false;
    if(!require(g_display_sync_requests==ordinary_syncs))return false;
    nds_gpu2d_render_scanline(0);
    if(!require(nds_gpu2d_survivor_current()==current&&current->identity==identity&&current->native_layers[10*4]==rgb6(0x001F)))return false;
    NdsGpu2dSaveState saved;
    if(!require(gpu2d_savestate_export(&saved)))return false;
    constexpr uint32_t marker=0xFF123456u;
    const unsigned back=saved.front^1;
    saved.framebuffers[back*2*256*192]=marker;
    std::string error;
    if(!require(gpu2d_savestate_import(saved,&error)&&!nds_gpu2d_survivor_building()&&!nds_gpu2d_survivor_pending()))return false;
    if(!require(g_fb[back][0][0]==marker))return false;
    // A partial restore stays canonical until the next row zero.
    nds_gpu2d_render_scanline(1);
    if(!require(!nds_gpu2d_survivor_building()&&g_fb[back][0][0]==marker))return false;
    nds_gpu2d_reset();g_unit[0].dispcnt=0x00010108;g_test_powercontrol=0x8202;
    nds_gpu2d_start_frame();g_unit[0].capture=0x80000000u;
    // Simulate a capture armed after GPU submission: the CPU image is stale
    // until the explicit observer synchronizes it, before the first fetch.
    g_capture_copy_pending=true;g_capture_saw_stale_copy=false;
    const auto cap_reads=g_capture_line_reads;
    for(int y=0;y<192;++y)nds_gpu2d_render_scanline(y);
    nds_gpu2d_vblank();
    if(!require(nds_gpu2d_survivor_pending()&&nds_gpu2d_survivor_pending()->capture&&g_capture_line_reads>cap_reads))return false;
    if(!require(!(nds_gpu2d_survivor_pending()->row(0)[s::Flags]&s::CompactObj)))return false;
    if(!require(!g_capture_copy_pending&&!g_capture_saw_stale_copy))return false;
    nds_gpu2d_set_survivors(false);nds_gpu2d_set_threaded(false,1);
    g_adaptive_hud_anchor=g_adaptive_skybox_fill=false;g_3d_output_width=256;g_test_powercontrol=0x8002;
    return true;
}

bool test_compact_survivor_rows() {
    namespace s=nds_survivors;
    nds_gpu2d_reset();
    std::array<uint8_t,0x4000> obj_vram{},bg_vram{};
    reset_obj_fixture(obj_vram);g_view.bg[0]=bg_vram.data();
    std::fill_n(obj_vram.data(),32,0x11);std::fill_n(bg_vram.data(),32,0x11);
    write16(g_palette,0,0x7C00);write16(g_palette,2,0x03E0);write16(g_palette,0x202,0x001F);
    set_obj(0,0,10,0);set_obj(1,0x0400,232,2u<<10);set_obj(2,0x0800,24,0);
    g_unit[0].dispcnt=0x0001B108u;g_unit[0].bgcnt[1]=1u<<8;
    g_unit[0].win[0]=16;g_unit[0].win[1]=8;g_unit[0].win[4]=192;g_unit[0].win[5]=0;
    g_unit[0].win[8]=0x32;g_unit[0].win[10]=0x3F;g_unit[0].win[11]=0x10;
    g_test_powercontrol=0x8202;g_3d_output_width=448;g_3d_render_xpos=0;g_3d_visible=true;
    g_adaptive_hud_anchor=true;g_adaptive_hud_center_width=64;g_adaptive_hud_gap_fill=true;
    g_adaptive_center_native=false;g_adaptive_center_max_polygons=0;g_adaptive_skybox_fill=true;
    nds_gpu2d_set_survivor_widths(448,448);nds_gpu2d_set_survivors(true);nds_gpu2d_set_threaded(true,2);
    nds_gpu2d_start_frame();
    const auto native_reads=g_native_line_reads,wide_reads=g_wide_line_reads,attr_reads=g_attribute_line_reads,syncs=g_display_sync_requests;
    const unsigned back=g_front^1;
    constexpr uint32_t base_marker=0xFF123456u,layer_marker=0xBADC0DEu;
    g_fb[back][0].fill(base_marker);
    nds_gpu2d_render_scanline(0);
    // The row's registers are immutable even when the next line changes route,
    // visibility, color effects and its center/wide placement decision.
    g_test_powercontrol=0x0202;g_3d_visible=false;g_3d_render_xpos=5;
    g_unit[0].bldcnt=0x0841;g_unit[0].master_bright=0x4003;g_unit[0].eva=7;g_unit[0].evb=9;
    nds_gpu2d_render_scanline(1);
    g_test_powercontrol=0x8202;g_3d_visible=true;g_3d_render_xpos=0;
    g_unit[0].dispcnt|=0x200;nds_gpu2d_render_scanline(2);
    g_unit[0].dispcnt&=~0x200u;
    // Compact rows must not touch the general four-word transport.
    std::fill_n(g_survivors[back].native_layers.data()+3*s::NativeWidth*4,s::NativeWidth*4,layer_marker);
    std::fill_n(g_survivors[back].wide_layers.data()+3*s::MaxWidth*4,s::MaxWidth*4,layer_marker);
    for(int y=3;y<192;++y)nds_gpu2d_render_scanline(y);
    nds_gpu2d_vblank();nds_gpu2d_start_frame();nds_gpu2d_finish_frame();
    const auto* frame=nds_gpu2d_survivor_current();
    if(!require(frame&&!frame->capture))return false;
    if(!require((frame->row(0)[s::Flags]&s::CompactObj)&&(frame->row(1)[s::Flags]&s::CompactObj)&&
        !(frame->row(2)[s::Flags]&s::CompactObj)&&(frame->row(3)[s::Flags]&s::CompactObj)))return false;
    if(!require(frame->row(0)[s::Backdrop]==rgb6(0x7C00)&&frame->row(0)[s::Screen]==0&&frame->row(1)[s::Screen]==1))return false;
    if(!require(frame->row(1)[s::MasterBright]==0x4003&&frame->row(1)[s::Bldcnt]==0x0841&&frame->row(1)[s::RenderX]==5&&
        !(frame->row(1)[s::Flags]&s::Visible3D)&&(frame->row(1)[s::Flags]&s::CenterNative)))return false;
    const uint32_t red=nds_gpu2d_pack_direct_pixel(rgb6(0x001F),0,0,true,0x32);
    const uint32_t alpha=nds_gpu2d_pack_direct_pixel(rgb6(0x001F),2,0xFF,true,0x3F);
    if(!require(frame->native_objects[10]==red&&frame->wide_objects[10]==red&&frame->wide_objects[106]!=red))return false;
    if(!require(frame->native_objects[232]==alpha&&frame->wide_objects[424]==alpha))return false;
    if(!require(frame->native_objects[24]==0x4040u&&frame->wide_objects[24]==0x4040u))return false;
    const auto* center=frame->wide_objects.data()+s::MaxWidth;
    const uint32_t black=nds_gpu2d_pack_direct_pixel(0,0,0,true,0x10);
    if(!require(center[0]==black&&center[95]==black&&center[96+10]==red&&center[352]==black&&center[447]==black))return false;
    if(!require(frame->native_layers[2*s::NativeWidth*4+10*4]==rgb6(0x001F)&&
        frame->native_layers[2*s::NativeWidth*4+10*4+2]==rgb6(0x03E0)))return false;
    if(!require(std::all_of(frame->native_layers.begin()+3*s::NativeWidth*4,frame->native_layers.begin()+4*s::NativeWidth*4,
        [](uint32_t value){return value==layer_marker;})&&
        std::all_of(frame->wide_layers.begin()+3*s::MaxWidth*4,frame->wide_layers.begin()+4*s::MaxWidth*4,
        [](uint32_t value){return value==layer_marker;})))return false;
    if(!require(g_fb[back][0][0]==base_marker&&g_fb[back][0][3*256]==base_marker))return false;
    if(!require(g_native_line_reads==native_reads&&g_wide_line_reads==wide_reads&&g_attribute_line_reads==attr_reads&&g_display_sync_requests==syncs))return false;
    nds_gpu2d_set_survivors(false);nds_gpu2d_set_threaded(false,1);
    g_adaptive_hud_anchor=g_adaptive_hud_gap_fill=g_adaptive_skybox_fill=false;
    g_3d_output_width=256;g_3d_render_xpos=0;g_test_powercontrol=0x8002;
    std::puts("[compact survivors] independent native/wide OBJ+windows, mixed rows, center margins and zero ordinary 3D reads");
    return true;
}

int main() {
    if (!test_window_raw_decode()) return 1;
    if (!test_window_enable_and_precedence()) return 2;
    if (!test_window_empty_and_scanner_eligibility()) return 3;
    if (!test_direct_scene_rejects_windows()) return 4;
    if (!test_direct_scene_rejects_render_xpos()) return 5;
    if (!test_direct_scene_rejects_center_native()) return 6;
    if (!test_direct_scene_centers_low_polygon_frames()) return 7;
    if (!test_compose_window_effects()) return 8;
    if (!test_obj_window_coverage()) return 9;
    if (!test_capture_serializes_and_matches()) return 10;
    if (!test_adaptive_helpers_match_serial()) return 11;
    if (!test_adaptive_window_x()) return 12;
    if (!test_adaptive_low_polygon_perspective_stays_wide()) return 13;
    if (!test_adaptive_windowed_scene_composites_wide()) return 14;
    if (!test_capture_uses_reference()) return 15;
    if (!test_direct_window_scanline_latch()) return 16;
    if (!test_native_aspect_hd_keeps_native_fallback()) return 17;
    if (!test_adaptive_hud_gap_fill()) return 18;
    if (!test_adaptive_hud_gap_composition()) return 19;
    if (!test_fixed_16_9_composition()) return 20;
    if (!test_direct_window_late_fallback()) return 21;
    if (!test_survivor_line_ownership()) return 22;
    if (!test_compact_survivor_rows()) return 23;
    if (!test_adaptive_hud_gap_source_mapping()) return 24;
    if (!test_adaptive_hud_gap_ignores_hud_sway()) return 25;
    return 0;
}
#endif
