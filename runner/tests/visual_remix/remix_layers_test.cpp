// Layer words recorded by the real 2D engine, the real video memory and the
// software 3D renderer, for pictures the adapter would submit. No game: the
// registers are set here the way games that draw 3D on both screens set them.
// The 3D engine feeds one screen per frame while display capture keeps its
// picture for the next frame, when the other engine shows it.
#define nds_powercontrol9 nds_unused_powercontrol9
#include "../video_savestate_test_stubs.cpp"
#undef nds_powercontrol9

#include "gpu2d.h"
#include "gpu2d_window.h"
#include "gpu3d.h"
#include "vram.h"
#include "remix_test_support.h"

#include <algorithm>
#include <array>
#include <initializer_list>

static uint16_t g_power = 0x820Fu;
uint16_t nds_powercontrol9() { return g_power; }

using namespace remix_test;

namespace {

constexpr int kPixels = 256 * 192;
constexpr unsigned kBankC = 2, kBankD = 3;

void command(uint8_t code, std::initializer_list<uint32_t> args = {}) {
    if (!args.size()) nds_gpu3d_write(0x04000400u + code * 4u, 0, 4);
    for (uint32_t value : args) nds_gpu3d_write(0x04000400u + code * 4u, value, 4);
    nds_gpu3d_run(g_runtime_cycles += 100000);
}

// A floor from right below the camera to `far` units away, `height` below it.
void draw_floor(int height, int far) {
    const auto vertex = [](int x, int y, int z) {
        command(0x23, {uint16_t(x) | (uint32_t(uint16_t(y)) << 16), uint16_t(z)});
    };
    command(0x10, {0});
    command(0x16, {4096, 0, 0, 0, 0, 4096, 0, 0, 0, 0, uint32_t(-4360), uint32_t(-4096),
                   0, 0, uint32_t(-2114), 0});
    command(0x10, {2});
    command(0x15);
    command(0x60, {0xBFFF0000});
    command(0x29, {0x001F00C0});
    command(0x20, {uint32_t(height > 5000 ? 0x03E0 : 0x001F)});
    command(0x40, {1});
    vertex(-7 * 4096, -height, -4096);
    vertex(7 * 4096, -height, -4096);
    vertex(7 * 4096, -height, -far);
    vertex(-7 * 4096, -height, -far);
    command(0x41);
    command(0x50, {0});
}

struct Shown {
    std::vector<uint32_t> pixels, words;
    nds_remix::DepthScale scale{};
};
struct Run {
    std::vector<std::array<Shown, 2>> frames;
    std::vector<uint8_t> banks;
};

Shown shown(int screen) {
    Shown out;
    const uint32_t* const pixels = nds_gpu2d_framebuffer(screen);
    out.pixels.assign(pixels, pixels + kPixels);
    const auto layers = nds_gpu2d_picture_layers(screen, 256);
    if (layers.words) out.words.assign(layers.words, layers.words + kPixels);
    out.scale = layers.scale;
    return out;
}

void setup() {
    nds_vram_reset();
    nds_gpu3d_reset();
    nds_gpu2d_reset();
    nds_gpu3d_use_soft_renderer(false);
    nds_gpu3d_set_power(0x820Fu);
    nds_gpu3d_write(0x04000060u, 0, 2);
    nds_gpu3d_write(0x04000350u, 0, 4);       // clear color: transparent
    nds_gpu3d_write(0x04000354u, 0x7FFFu, 2);
    command(0x60, {0xBFFF0000});
    // Engine A: the 3D layer, and a box darkened through window 0.
    nds_gpu2d_write(0x04000000u, 0x00012108u, 4);
    nds_gpu2d_write(0x04000008u, 0x0002u, 2);
    nds_gpu2d_write(0x04000040u, 0x28C8u, 2);
    nds_gpu2d_write(0x04000044u, 0x648Cu, 2);
    nds_gpu2d_write(0x04000048u, 0x00010021u, 4);
    nds_gpu2d_write(0x04000050u, 0x00C1u, 2);
    nds_gpu2d_write(0x04000054u, 8u, 2);
    // Engine B: BG2 as a 256 x 256 direct-color bitmap.
    nds_gpu2d_write(0x0400100Cu, 0x4084u, 2);
    nds_gpu2d_write(0x04001020u, 0x0100u, 4);
    nds_gpu2d_write(0x04001024u, 0x01000000u, 4);
    nds_gpu2d_write(0x04001028u, 0, 4);
    nds_gpu2d_write(0x0400102Cu, 0, 4);
    // Twelve 64 x 64 bitmap sprites that cover the screen.
    for (uint32_t i = 0; i < 128; ++i) {
        const uint32_t x = (i % 4) * 64, y = (i / 4) * 64, at = 0x07000400u + i * 8;
        nds_video_write(9, at, i < 12 ? (y | 0x0C00u) : 0x0200u, 2);
        nds_video_write(9, at + 2, x | 0xC000u, 2);
        nds_video_write(9, at + 4, (x / 8) | ((y / 8) << 5) | 0xF000u, 2);
    }
}

void render_frame() {
    nds_gpu2d_start_frame();
    nds_gpu3d_start_frame();
    for (int y = 0; y < 192; ++y) nds_gpu2d_render_scanline(y);
    nds_gpu2d_vblank();
    nds_gpu3d_vblank();
}

void end_frame() {
    nds_gpu3d_vcount144();
    nds_gpu3d_vcount215();
    nds_gpu2d_finish_frame();
}

// Frame n shows scene n % 2 live on screen n % 2 and captures it. The other
// screen shows what the frame before captured.
void route(int frame) {
    const bool top = frame % 2 == 0;
    g_power = top ? 0x820Fu : 0x020Fu;
    nds_vram_map(kBankC, top ? 0x80u : 0x84u);
    nds_vram_map(kBankD, top ? 0x84u : 0x80u);
    // Bank D reaches engine B as sprites, bank C as a background.
    nds_gpu2d_write(0x04001000u, top ? 0x00011020u : 0x00010405u, 4);
    nds_gpu2d_write(0x04000064u, 0x80300000u | ((top ? kBankC : kBankD) << 16), 4);
}

Run play(bool view, bool threaded) {
    nds_gpu2d_set_layer_view(false);
    setup();
    nds_gpu2d_set_threaded(threaded, 2);
    nds_gpu2d_set_layer_view(view);
    Run run;
    for (int frame = 0; frame < 8; ++frame) {
        // What frame + 1 shows.
        draw_floor(frame % 2 ? 4096 : 6000, frame % 2 ? 7 * 4096 : 3 * 4096);
        render_frame();
        route(frame + 1);
        end_frame();
        run.frames.push_back({shown(0), shown(1)});
    }
    for (unsigned bank : {kBankC, kBankD}) {
        const uint8_t* const data = nds_vram_bank_data(bank);
        run.banks.insert(run.banks.end(), data, data + 0x20000);
    }
    return run;
}

bool in_box(int i) {
    const int x = i % 256, y = i / 256;
    return x >= 0x28 && x < 0xC8 && y >= 0x64 && y < 0x8C;
}

void test_both_screens(bool threaded) {
    using namespace nds_remix;
    const Run off = play(false, threaded);
    const Run on = play(true, threaded);
    // Asking for the layers changes neither a picture nor the captured memory.
    CHECK(off.banks == on.banks);
    for (std::size_t n = 0; n < on.frames.size(); ++n)
        for (int screen = 0; screen < 2; ++screen) {
            CHECK(off.frames[n][screen].pixels == on.frames[n][screen].pixels);
            CHECK(off.frames[n][screen].words.empty());
        }
    for (std::size_t n = 3; n < on.frames.size(); ++n) {
        const int live = int(n % 2), other = live ^ 1;
        const Shown& now = on.frames[n][live];
        const Shown& before = on.frames[n - 1][other];
        const Shown& captured = on.frames[n][other];
        // Both pictures have depth on every frame, so neither flickers.
        CHECK(now.words.size() == kPixels && captured.words.size() == kPixels);
        if (now.words.size() != kPixels || captured.words.size() != kPixels) continue;
        // The captured picture has exactly the words it had when it was live.
        CHECK(captured.words == before.words);
        CHECK(captured.scale.valid && captured.scale.far_w == before.scale.far_w &&
              captured.scale.near_w == before.scale.near_w && captured.scale.p == before.scale.p);
        CHECK(now.scale.far_w != captured.scale.far_w);  // two scenes, two scales
        int scene = 0, box = 0, sky = 0;
        for (int i = 0; i < kPixels; ++i) {
            const uint32_t word = captured.words[i];
            scene += word < kLayerOverlay;
            sky += word == kLayerBehind;
            box += in_box(i) && word == kLayerOverlay;
            if (!in_box(i) && word == kLayerOverlay) box = -kPixels;
        }
        // The whole darkened box is protected and nothing else is.
        CHECK(box == 0xA0 * 0x28);
        CHECK(scene > 5000 && sky > 5000);
        // The floor gets nearer towards the bottom of the picture.
        const auto depth = [&](int y) { return depth_01(captured.words[y * 256 + 10], captured.scale); };
        CHECK(depth(190) < depth(170) && depth(170) < depth(150));
    }
}

// The last frame left bank C with a picture. What the game writes over it is
// not part of that picture, and the display controller can show it directly.
void test_overwritten_and_direct() {
    using namespace nds_remix;
    play(true, false);
    const Shown before = shown(0);
    nds_gpu2d_write(0x04000064u, 0, 4);
    route(1);
    nds_gpu2d_write(0x04000064u, 0, 4);
    for (uint32_t x = 100; x < 108; ++x) nds_video_write(9, 0x06200000u + (150 * 256 + x) * 2, 0xFFFFu, 2);
    render_frame();
    end_frame();
    const Shown after = shown(0);
    CHECK(after.words.size() == kPixels);
    if (after.words.size() == kPixels) {
        int overlay = 0, scene = 0;
        for (int x = 0; x < 256; ++x) {
            const uint32_t word = after.words[150 * 256 + x];
            overlay += word == kLayerOverlay && x >= 100 && x < 108;
            scene += word < kLayerOverlay;
        }
        CHECK(overlay == 8 && scene == 256 - 8);
    }
    // Display mode 2: engine A shows bank C itself.
    g_power = 0x820Fu;
    nds_vram_map(kBankC, 0x80u);
    nds_gpu2d_write(0x04000000u, 0x000A0000u, 4);
    render_frame();
    end_frame();
    const Shown direct = shown(0);
    CHECK(direct.words == after.words);
    // Nothing captured is left once the view was off.
    nds_gpu2d_set_layer_view(false);
    nds_gpu2d_set_layer_view(true);
    render_frame();
    end_frame();
    CHECK(shown(0).words.empty() && shown(1).words.empty());
    (void)before;
}

void test_window_box() {
    // WIN1H, WIN0H order in memory: end, start. WININ 0/1, WINOUT, OBJ window.
    const auto box = [](uint32_t dispcnt, std::array<uint8_t, 12> win, uint16_t bldcnt, uint32_t evy) {
        return nds_gpu2d_window_box({dispcnt, win.data()}, bldcnt, evy, 1);
    };
    const std::array<uint8_t, 12> text{240, 16, 0, 0, 139, 100, 0, 0, 0x39, 0, 0x17, 0};
    CHECK(box(0x2000, text, 0x00C1, 8));       // darkened box behind text
    CHECK(box(0x2000, text, 0x0081, 8));       // brightened
    CHECK(!box(0x0000, text, 0x00C1, 8));      // window off
    CHECK(!box(0x2000, text, 0x00C1, 0));      // no strength
    CHECK(!box(0x2000, text, 0x00C2, 8));      // another layer
    CHECK(!box(0x2000, text, 0x0041, 8));      // alpha blending
    auto win = text;
    win[10] = 0x37;                             // the effect applies outside too
    CHECK(!box(0x2000, win, 0x00C1, 8));
    win = text;
    win[8] = 0x19;                              // and not inside
    CHECK(!box(0x2000, win, 0x00C1, 8));
    win = text;
    win[0] = 255; win[1] = 0; win[4] = 192; win[5] = 0;  // a fade of the whole screen
    CHECK(!box(0x2000, win, 0x00C1, 8));
    win[4] = 60;                                // full width, not full height
    CHECK(box(0x2000, win, 0x00C1, 8));
    win = text;
    win[11] = 0x20;                             // a shape made of sprites
    CHECK(!box(0xA000, win, 0x00C1, 8));
    CHECK(box(0x2000, win, 0x00C1, 8));        // whose window is off
}

}  // namespace

int main() {
    test_window_box();
    test_both_screens(false);
    test_both_screens(true);
    test_overwritten_and_direct();
    nds_gpu2d_set_layer_view(false);
    nds_gpu2d_stop();
    return finish("visual_remix_layers_test");
}
