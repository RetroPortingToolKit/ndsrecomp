// remix_layers.h -- which layer a presented pixel shows, and how far away it is.
//
// The renderers know per pixel whether the 3D layer or a 2D layer won, and the
// 3D engine keeps a depth buffer. While a remix is active they record that as
// one word per pixel, next to the picture it belongs to. The Visual Remix
// adapter turns the words into the depth and the HUD mask a core receives.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace nds_remix {

// Below kLayerOverlay the 3D layer is shown and the word is its raw 24-bit
// depth value.
inline constexpr std::uint32_t kLayerOverlay = 0x01000000u;  // 2D in front of the 3D layer
inline constexpr std::uint32_t kLayerBehind = 0x02000000u;   // 2D seen through an empty 3D layer

// Turns a raw depth value into distance. The DS stores either W itself or
// Z/W; for the latter Z = p*W + q holds for every vertex of one projection.
struct DepthScale {
    bool valid = false;
    bool w_buffer = false;
    float p = 0, q = 0;          // clip Z = p*W + q, in the engine's 20.12 units
    float near_w = 0, far_w = 1; // W that becomes depth 0 and depth 1
};

// The scale to use for a new frame. The far distance follows the scene, so it
// moves in small steps and jumps only when the scene is a different one. The
// projection itself is held while it stays the same within rounding.
inline DepthScale settle(const DepthScale& held, const DepthScale& fresh) {
    if (!held.valid || !fresh.valid || held.w_buffer != fresh.w_buffer) return fresh;
    DepthScale next = held;
    const auto close = [](float x, float y) { return std::fabs(x - y) <= 0.02f * std::fabs(y); };
    if (!close(held.near_w, fresh.near_w) || !close(held.p, fresh.p)) next = fresh;
    const float ratio = fresh.far_w / held.far_w;
    next.far_w = ratio > 4.0f || ratio < 0.25f
        ? fresh.far_w : held.far_w + (fresh.far_w - held.far_w) * 0.05f;
    return next;
}

// How far the scene reaches. A sky dome stands several times farther away than
// anything else, so the extent ends at the widest gap when that gap is large
// and at least half of the polygons lie in front of it.
inline float scene_extent(std::vector<std::int32_t> far_ends) {
    if (far_ends.empty()) return 0;
    std::sort(far_ends.begin(), far_ends.end());
    std::size_t last = far_ends.size() - 1;
    double widest = 3.0;
    for (std::size_t i = far_ends.size() / 2; i + 1 < far_ends.size(); ++i) {
        const double gap = double(far_ends[i + 1]) / std::max(1, far_ends[i]);
        if (gap >= widest) { widest = gap; last = i; }
    }
    return float(far_ends[last]);
}

// The nearest and the farthest vertex of one perspective polygon in clip space.
struct ClipSpan {
    std::int32_t w0 = 0, z0 = 0, w1 = 0, z1 = 0;
};

// Recover the projection most polygons of a frame share. A frame may mix
// projections (a sky box, a held item), so this looks for the one that the
// largest number of polygons agrees with and then refines it on those.
inline DepthScale fit_depth_scale(const std::vector<ClipSpan>& spans, bool w_buffer) {
    constexpr float kMaxW = 16777215.0f;
    DepthScale scale;
    const auto fits = [](double p, double q, std::int32_t w, std::int32_t z) {
        return std::fabs(double(z) - (p * w + q)) <= 4.0 + double(w) / 1024.0;
    };
    std::size_t usable = 0;
    const auto steep = [](const ClipSpan& s) { return s.w1 - s.w0 >= std::max(16, s.w1 / 16); };
    for (const ClipSpan& s : spans) usable += steep(s) ? 1u : 0u;
    if (!usable) return scale;
    const std::size_t step = std::max<std::size_t>(1, usable / 48);
    std::size_t best = 0, index = 0;
    double best_p = 0, best_q = 0;
    for (const ClipSpan& s : spans) {
        if (!steep(s) || index++ % step) continue;
        const double p = double(s.z1 - s.z0) / double(s.w1 - s.w0);
        const double q = double(s.z0) - p * s.w0;
        if (p < 0.5 || p > 2.0 || q >= 0) continue;
        std::size_t score = 0;
        for (const ClipSpan& t : spans)
            score += fits(p, q, t.w0, t.z0) && fits(p, q, t.w1, t.z1) ? 1u : 0u;
        if (score > best) { best = score; best_p = p; best_q = q; }
    }
    if (!best) return scale;
    double n = 0, sw = 0, sz = 0, sww = 0, swz = 0;
    std::vector<std::int32_t> far_ends;
    for (const ClipSpan& t : spans) {
        if (!fits(best_p, best_q, t.w0, t.z0) || !fits(best_p, best_q, t.w1, t.z1)) continue;
        far_ends.push_back(t.w1);
        for (int end = 0; end < 2; ++end) {
            const double w = end ? t.w1 : t.w0, z = end ? t.z1 : t.z0;
            n += 1; sw += w; sz += z; sww += w * w; swz += w * z;
        }
    }
    const double det = n * sww - sw * sw;
    if (det > 0) {
        const double p = (n * swz - sw * sz) / det, q = (sz - p * sw) / n;
        if (p > 0.5 && p < 2.0 && q < 0) { best_p = p; best_q = q; }
    }
    scale.p = float(best_p);
    scale.q = float(best_q);
    scale.w_buffer = w_buffer;
    scale.near_w = float(-best_q / (1.0 + best_p));
    // Many games put the far plane far behind everything they draw, or have
    // none at all. Twice the extent of the scene keeps contrast in the scene
    // and leaves room behind its farthest wall; what lies beyond it, a sky
    // dome for example, is at depth 1.
    const float plane = best_p > 1.0 ? std::min(kMaxW, float(-best_q / (best_p - 1.0))) : kMaxW;
    scale.far_w = std::min(plane, 2.0f * scene_extent(std::move(far_ends)));
    scale.valid = scale.near_w > 0 && scale.far_w > scale.near_w * 1.01f;
    return scale;
}

// Distance between near_w (0) and far_w (1), linear in W.
inline float depth_01(std::uint32_t raw, const DepthScale& s) {
    float w = float(raw);
    if (!s.w_buffer) {
        const float ndc = (float(raw) * (1.0f / 512.0f) - 16383.0f) * (1.0f / 16384.0f);
        const float below = s.p - ndc;
        w = below > 0 ? -s.q / below : s.far_w;
    }
    return std::clamp((w - s.near_w) / (s.far_w - s.near_w), 0.0f, 1.0f);
}

}  // namespace nds_remix
