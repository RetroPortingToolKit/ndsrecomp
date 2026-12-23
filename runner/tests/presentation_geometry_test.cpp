#undef NDEBUG // Keep the geometry/input assertions active in Release test builds.
#include "presentation_geometry.h"
#include <cassert>
#include <cmath>
#include <utility>

namespace {

// Click the centre of DS touch pixel (tx, ty) in a window and check that the
// frontend's mapping (window -> canvas -> touch) lands on that same pixel.
void check_every_touch_pixel(NdsScreenLayout layout, NdsCanvasFit fit,
                             int top_width, int bottom_width,
                             int window_width, int window_height, float density, int gap = 0) {
    const auto placement = nds_screen_placement(layout, top_width, bottom_width,
        NdsPipCorner::BottomRight, NdsPipMainScreen::Top, gap);
    const int canvas_width = layout == NdsScreenLayout::Separate ? bottom_width : placement.width;
    const NdsWindowCanvas canvas{canvas_width, placement.height, fit};
    // A separate touch window holds only the bottom LCD at the canvas origin.
    auto bottom = placement;
    if (layout == NdsScreenLayout::Separate) bottom.screens[1].x = 0;
    const auto touch = nds_bottom_touch_rect(bottom, bottom_width);
    const int pixel_width = int(std::lround(window_width * density));
    const int pixel_height = int(std::lround(window_height * density));
    const auto shown = nds_canvas_layout(canvas, pixel_width, pixel_height);
    assert(shown.width > 0 && shown.height > 0);
    assert(shown.width <= pixel_width && shown.height <= pixel_height);
    // Integer fit keeps whole multiples whenever 1x fits; never crops.
    if (fit == NdsCanvasFit::Integer && pixel_width >= canvas.width && pixel_height >= canvas.height)
        assert(shown.integer_scale > 0 && shown.width == canvas.width * shown.integer_scale);
    // A touch pixel must cover at least one window unit for the round trip.
    if (float(shown.width) / canvas.width / density < 1.0f ||
        float(shown.height) / canvas.height / density < 1.0f) return;
    for (int ty = 0; ty < 192; ++ty) {
        for (int tx = 0; tx < 256; ++tx) {
            const float cx = touch.x + (tx + 0.5f) * touch.w / 256.0f;
            const float cy = touch.y + (ty + 0.5f) * touch.h / 192.0f;
            float wx{}, wy{};
            assert(nds_canvas_point_to_window(canvas, window_width, window_height,
                pixel_width, pixel_height, cx, cy, &wx, &wy));
            float lx{}, ly{};
            assert(nds_window_point_to_canvas(canvas, window_width, window_height,
                pixel_width, pixel_height, wx, wy, &lx, &ly));
            float hit_x{}, hit_y{};
            assert(nds_screen_touch_position(bottom, bottom_width, lx, ly, &hit_x, &hit_y));
            assert(int(hit_x) == tx && int(hit_y) == ty);
        }
    }
}

} // namespace

int main() {
    // Stacked 256x384 in a 2x window: whole-pixel scale, no bars.
    const NdsWindowCanvas stacked{256, 384, NdsCanvasFit::Integer};
    auto l = nds_canvas_layout(stacked, 512, 768);
    assert(l.x == 0 && l.y == 0 && l.width == 512 && l.height == 768 && l.integer_scale == 2);
    float x{}, y{};
    assert(nds_window_point_to_canvas(stacked, 512, 768, 512, 768, 256, 576, &x, &y));
    assert(x == 128 && y == 288);

    // Odd window: centred 2x with bars; clicks in the bars stay outside.
    l = nds_canvas_layout(stacked, 700, 900);
    assert(l.x == 94 && l.y == 66 && l.width == 512 && l.height == 768);
    assert(!nds_window_point_to_canvas(stacked, 700, 900, 700, 900, 10, 450, &x, &y));
    assert(x < 0);

    // Below 1x: proportional downscale, never a crop.
    l = nds_canvas_layout(stacked, 200, 400);
    assert(l.width == 200 && l.height == 300 && l.y == 50 && l.integer_scale == 0);

    // High-DPI: window points vs drawable pixels.
    assert(nds_window_point_to_canvas(stacked, 512, 768, 1024, 1536, 256, 576, &x, &y));
    assert(x == 128 && y == 288);
    float wx{}, wy{};
    assert(nds_canvas_point_to_window(stacked, 512, 768, 1024, 1536, 128, 288, &wx, &wy));
    assert(wx == 256 && wy == 576);

    // Picture-in-picture: largest contained fit, rounded to drawable pixels.
    const NdsWindowCanvas pip{448, 192, NdsCanvasFit::Adaptive};
    l = nds_canvas_layout(pip, 1000, 500);
    assert(l.width == 1000 && l.height == 429 && l.x == 0 && l.y == 35);
    const auto inset = nds_canvas_rect_to_device(l, pip, {346, 114, 96, 72});
    assert(inset.x == 772 && inset.w == 215);

    // Integer rectangles map to whole pixels.
    l = nds_canvas_layout(stacked, 768, 1152);
    const auto bottom = nds_canvas_rect_to_device(l, stacked, {0, 192, 256, 192});
    assert(bottom.x == 0 && bottom.y == 576 && bottom.w == 768 && bottom.h == 576);

    // No canvas: no mapping.
    assert(!nds_window_point_to_canvas({}, 100, 100, 100, 100, 1, 1, &x, &y));

    // Every DS touch pixel, every layout, several window sizes and densities.
    const int sizes[][2]{{256, 384}, {512, 768}, {700, 900}, {1920, 1080}, {333, 517}, {1366, 768}};
    for (const auto& size : sizes) {
        for (float density : {1.0f, 1.5f, 2.0f}) {
            check_every_touch_pixel(NdsScreenLayout::Stacked, NdsCanvasFit::Integer, 256, 256, size[0], size[1], density);
            check_every_touch_pixel(NdsScreenLayout::Stacked, NdsCanvasFit::Integer, 448, 448, size[0], size[1], density);
            check_every_touch_pixel(NdsScreenLayout::Separate, NdsCanvasFit::Integer, 256, 256, size[0], size[1], density);
            check_every_touch_pixel(NdsScreenLayout::Separate, NdsCanvasFit::Integer, 448, 352, size[0], size[1], density);
            check_every_touch_pixel(NdsScreenLayout::PictureInPicture, NdsCanvasFit::Adaptive, 448, 256, size[0], size[1], density);
        }
    }

    // At each size every touch pixel still maps to itself at any scale, and the
    // gap itself is no touch.
    for (const auto size : {NdsScreenGap::Off, NdsScreenGap::Narrow, NdsScreenGap::Medium, NdsScreenGap::Console}) {
        const int gap = nds_screen_gap_lines(size);
        for (const auto& [w, h] : {std::pair{512, 768 + 2 * gap}, {700, 1000}, {300, 500}, {1920, 1080}})
            check_every_touch_pixel(NdsScreenLayout::Stacked, NdsCanvasFit::Integer, 256, 256, w, h, 1.0f, gap);
        check_every_touch_pixel(NdsScreenLayout::Stacked, NdsCanvasFit::Integer, 256, 256, 512, 768 + 2 * gap, 1.5f, gap);
        const auto placed = nds_screen_placement(NdsScreenLayout::Stacked, 256, 256,
            NdsPipCorner::BottomRight, NdsPipMainScreen::Top, gap);
        assert(placed.height == 384 + gap && placed.screens[0].y == 0 && placed.screens[1].y == 192 + gap);
        for (int y = 0; y < 192 + gap; ++y)
            assert(!nds_screen_touch_position(placed, 256, 128, float(y) + 0.5f, nullptr, nullptr));
        assert(nds_screen_touch_position(placed, 256, 128, float(192 + gap), nullptr, nullptr));
    }
    assert(nds_screen_gap_lines(NdsScreenGap::Off) == 0 && nds_screen_gap_lines(NdsScreenGap::Narrow) == 32 &&
           nds_screen_gap_lines(NdsScreenGap::Medium) == 64 &&
           nds_screen_gap_lines(NdsScreenGap::Console) == 88);
}
