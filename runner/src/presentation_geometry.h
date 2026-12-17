#pragma once
// Host output geometry for the DS windows. Where each LCD sits on a window's
// logical canvas (screen_layout.h) is DS policy and stays here; fitting that
// canvas into the drawable, mapping canvas rectangles to drawable pixels and
// the inverse pointer mapping come from recomp-presentation-core.
#include <algorithm>
#include <cmath>
#include <cstdint>

#include <retro_presentation/layout.hpp>

#include "screen_layout.h"

using NdsPresentationLayout = retro::presentation::PresentationLayout;

// Integer: whole-pixel multiples, proportional downscale below 1x.
// Adaptive: the largest contained rectangle, rounded to drawable pixels.
enum class NdsCanvasFit : uint8_t { Integer, Adaptive };

struct NdsWindowCanvas {
    int width = 0, height = 0;  // logical canvas; zero = no pointer mapping
    NdsCanvasFit fit = NdsCanvasFit::Integer;
    bool valid() const { return width > 0 && height > 0; }
};

inline NdsPresentationLayout nds_canvas_layout(const NdsWindowCanvas& canvas,
                                               int pixel_width, int pixel_height) {
    if (!canvas.valid()) return {};
    return canvas.fit == NdsCanvasFit::Integer
        ? retro::presentation::compute_integer_presentation_layout(
              pixel_width, pixel_height, canvas.width, canvas.height)
        : retro::presentation::compute_adaptive_presentation_layout(
              pixel_width, pixel_height, canvas.width, canvas.height);
}

struct NdsPixelRect { float x{}, y{}, w{}, h{}; };

// Canvas rectangle -> drawable pixels (top-left origin). Integer layouts give
// whole pixels; adaptive ones keep the exact fractional edges for SDL.
inline NdsPixelRect nds_canvas_rect_to_pixels(const NdsPresentationLayout& layout,
                                              const NdsWindowCanvas& canvas,
                                              int x, int y, int w, int h) {
    float x0{}, y0{}, x1{}, y1{};
    retro::presentation::logical_point_to_presentation(
        layout, canvas.width, canvas.height, float(x), float(y), &x0, &y0);
    retro::presentation::logical_point_to_presentation(
        layout, canvas.width, canvas.height, float(x + w), float(y + h), &x1, &y1);
    return {x0, y0, x1 - x0, y1 - y0};
}

// The same rectangle snapped to whole drawable pixels by rounding both edges,
// for GL viewports. Never narrower than one pixel.
inline NdsScreenRect nds_canvas_rect_to_device(const NdsPresentationLayout& layout,
                                               const NdsWindowCanvas& canvas,
                                               const NdsScreenRect& r) {
    const auto p = nds_canvas_rect_to_pixels(layout, canvas, r.x, r.y, r.w, r.h);
    const int x0 = int(std::lround(p.x)), y0 = int(std::lround(p.y));
    const int x1 = int(std::lround(p.x + p.w)), y1 = int(std::lround(p.y + p.h));
    return {x0, y0, std::max(1, x1 - x0), std::max(1, y1 - y0)};
}

// SDL reports pointers in window coordinates; the drawable may be denser
// (high-DPI). Scale into drawable pixels, then invert the presented layout.
// The mapped point is written even outside the canvas (letterbox bars).
inline bool nds_window_point_to_canvas(const NdsWindowCanvas& canvas,
                                       int window_width, int window_height,
                                       int pixel_width, int pixel_height,
                                       float window_x, float window_y,
                                       float* canvas_x, float* canvas_y) {
    if (!canvas.valid() || window_width <= 0 || window_height <= 0) return false;
    const auto layout = nds_canvas_layout(canvas, pixel_width, pixel_height);
    return retro::presentation::presentation_point_to_logical(
        layout, canvas.width, canvas.height,
        window_x * float(pixel_width) / float(window_width),
        window_y * float(pixel_height) / float(window_height),
        canvas_x, canvas_y);
}

inline bool nds_canvas_point_to_window(const NdsWindowCanvas& canvas,
                                       int window_width, int window_height,
                                       int pixel_width, int pixel_height,
                                       float canvas_x, float canvas_y,
                                       float* window_x, float* window_y) {
    if (!canvas.valid() || pixel_width <= 0 || pixel_height <= 0) return false;
    const auto layout = nds_canvas_layout(canvas, pixel_width, pixel_height);
    if (layout.width <= 0 || layout.height <= 0) return false;
    float x{}, y{};
    retro::presentation::logical_point_to_presentation(
        layout, canvas.width, canvas.height, canvas_x, canvas_y, &x, &y);
    if (window_x) *window_x = x * float(window_width) / float(pixel_width);
    if (window_y) *window_y = y * float(window_height) / float(pixel_height);
    return true;
}
