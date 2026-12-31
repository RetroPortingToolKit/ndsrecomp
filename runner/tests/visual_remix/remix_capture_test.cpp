// What the Visual Remix adapter hands to a core, checked with a recording core
// defined here. The test links the adapter and nothing else of the runner: no
// 2D or 3D renderer, no bus, no scheduler. That it links at all shows the
// adapter reads no emulator state.
#include "nds_remix.h"

#include "recomp_remix_api.h"
#include "remix_test_support.h"
#include "remix_workers.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using namespace remix_test;

// ---- recording core -------------------------------------------------------
// What came with one picture. `count` is the number of submits since the last
// frame of the same context, so an old one is never mistaken for a new one.
struct Submit {
    int count = 0;
    int width = 0, height = 0;
    bool lists = false;  // draw records or matrices came along
    std::vector<float> depth;
    std::vector<std::uint32_t> mask;  // empty when none was submitted
};

struct RrmxContext {
    int id = 0;
    Submit pending;
    std::vector<std::uint32_t> output;
    int out_w = 0, out_h = 0;
};

namespace {

struct Frame {
    int context = 0;
    int width = 0, height = 0;
    std::size_t stride = 0;
    std::vector<std::uint32_t> pixels;
    Submit submit;
};

struct Spy {
    int created = 0, destroyed = 0, live = 0;
    int fail_create_at = 0;        // 1-based create call that fails; 0 = never
    int lose_device_context = 0;   // context id whose next frame reports loss
    bool device_lost = false;
    bool decline = false;          // frames are declined, the device is fine
    int scale = 1;                 // 1 = change the base frame in place
    bool translucent_output = false;
    int lists_2d = 0;
    std::vector<RrmxCreateDesc> descs;
    std::vector<std::string> roots;
    std::vector<Frame> frames;
    std::vector<int> destroy_order;
    int calls_after_destroy = 0;
    std::vector<int> dead;
};
Spy g_spy;

bool is_dead(const RrmxContext* ctx) {
    for (int id : g_spy.dead)
        if (ctx && id == ctx->id) return true;
    return false;
}

}  // namespace

extern "C" {

uint32_t rrmx_api_version(void) { return RECOMP_REMIX_API_VERSION; }
void rrmx_api_get_build_info(RrmxBuildInfo* out) {
    if (!out) return;
    out->api_version = RECOMP_REMIX_API_VERSION;
    out->core_present = true;
    out->platform_supported = true;
    out->core_version = "spy";
    out->version_tag = "remix-spy-1";
    out->default_backend = "spy";
    out->compiled_backends_mask = RRMX_BACKEND_MASK_NONE;
}
bool rrmx_api_core_present(void) { return true; }
bool rrmx_api_platform_supported(char* notice, size_t cap) {
    if (notice && cap) notice[0] = '\0';
    return true;
}
RrmxStatus rrmx_api_create(const RrmxCreateDesc* desc, RrmxContext** out_ctx, char* err, size_t cap) {
    if (out_ctx) *out_ctx = nullptr;
    if (!desc || !out_ctx) return RRMX_STATUS_INVALID_ARGUMENT;
    ++g_spy.created;
    g_spy.descs.push_back(*desc);
    g_spy.roots.push_back(desc->package_root ? desc->package_root : "");
    if (g_spy.fail_create_at == g_spy.created) {
        if (err && cap) std::snprintf(err, cap, "spy refused this package");
        return RRMX_STATUS_PACKAGE_INVALID;
    }
    auto* ctx = new RrmxContext;
    ctx->id = g_spy.created;
    ++g_spy.live;
    *out_ctx = ctx;
    return RRMX_STATUS_OK;
}
void rrmx_api_destroy(RrmxContext* ctx) {
    if (!ctx) return;
    ++g_spy.destroyed;
    --g_spy.live;
    g_spy.destroy_order.push_back(ctx->id);
    g_spy.dead.push_back(ctx->id);
    // Leaked on purpose: a later call on it is counted, not a crash.
}
void rrmx_api_submit_layers_2d(RrmxContext*, const RrmxLayer2D*, size_t) { ++g_spy.lists_2d; }
void rrmx_api_submit_sprites_2d(RrmxContext*, const RrmxSprite2D*, size_t) { ++g_spy.lists_2d; }
void rrmx_api_submit_frame_3d(RrmxContext* ctx, const RrmxFrame3D* frame) {
    if (is_dead(ctx)) { ++g_spy.calls_after_destroy; return; }
    Submit& submit = ctx->pending;
    const int count = submit.count + 1;
    submit = {};
    submit.count = count;
    submit.width = frame->width;
    submit.height = frame->height;
    submit.lists = frame->draws || frame->draw_count;
    for (int y = 0; frame->depth_01 && y < frame->height; ++y) {
        const float* row = frame->depth_01 + std::size_t(y) * frame->depth_stride_floats;
        submit.depth.insert(submit.depth.end(), row, row + frame->width);
    }
    if (frame->hud_mask_argb)
        submit.mask.assign(frame->hud_mask_argb,
                           frame->hud_mask_argb + std::size_t(frame->width) * std::size_t(frame->height));
}
bool rrmx_api_on_frame_argb(RrmxContext* ctx, uint32_t* pixels, size_t stride, int width, int height) {
    if (is_dead(ctx)) { ++g_spy.calls_after_destroy; return false; }
    Frame frame;
    frame.context = ctx->id;
    frame.width = width;
    frame.height = height;
    frame.stride = stride;
    frame.submit = std::move(ctx->pending);
    ctx->pending = {};
    frame.pixels.assign(pixels, pixels + std::size_t(width) * std::size_t(height));
    g_spy.frames.push_back(std::move(frame));
    if (g_spy.lose_device_context == ctx->id) {
        g_spy.device_lost = true;
        return false;
    }
    if (g_spy.decline) return false;
    const std::uint32_t alpha = g_spy.translucent_output ? 0x40000000u : 0xff000000u;
    if (g_spy.scale <= 1) {
        // In place: invert the colours.
        for (std::size_t i = 0; i < std::size_t(width) * std::size_t(height); ++i)
            pixels[i] = alpha | (~pixels[i] & 0x00ffffffu);
        ctx->out_w = ctx->out_h = 0;
        return true;
    }
    ctx->out_w = width * g_spy.scale;
    ctx->out_h = height * g_spy.scale;
    ctx->output.resize(std::size_t(ctx->out_w) * std::size_t(ctx->out_h));
    for (int y = 0; y < ctx->out_h; ++y)
        for (int x = 0; x < ctx->out_w; ++x)
            ctx->output[std::size_t(y) * ctx->out_w + x] =
                alpha | (pixels[std::size_t(y / g_spy.scale) * stride + x / g_spy.scale] & 0x00ffffffu);
    return true;
}
bool rrmx_api_get_output_frame_argb(const RrmxContext* ctx, const uint32_t** out_pixels,
                                    int* out_w, int* out_h, int* out_scale) {
    if (is_dead(ctx)) { ++g_spy.calls_after_destroy; return false; }
    if (!ctx || !ctx->out_w) return false;
    if (out_pixels) *out_pixels = ctx->output.data();
    if (out_w) *out_w = ctx->out_w;
    if (out_h) *out_h = ctx->out_h;
    if (out_scale) *out_scale = g_spy.scale;
    return true;
}
bool rrmx_api_has_active_overrides(const RrmxContext*) { return true; }
const char* rrmx_api_active_backend_name(const RrmxContext* ctx) {
    if (is_dead(ctx)) ++g_spy.calls_after_destroy;
    return g_spy.device_lost ? "none" : "spy";
}
const char* rrmx_api_status_message(RrmxStatus) { return "spy status"; }

}  // extern "C"

namespace {

constexpr int kW = 256, kH = 192;

// Exactly one submit of the picture's own size came with this frame.
bool matched(const Frame& frame) {
    return frame.submit.count == 1 && !frame.submit.lists && frame.submit.width == frame.width &&
           frame.submit.height == frame.height &&
           frame.submit.depth.size() == std::size_t(frame.width) * std::size_t(frame.height);
}

bool flat(const Frame& frame) {
    if (!matched(frame) || !frame.submit.mask.empty()) return false;
    for (float depth : frame.submit.depth)
        if (depth != 0.0f) return false;
    return true;
}

void test_inactive() {
    const auto picture = test_picture(kW, kH, 1);
    const auto before = picture;
    int w = -1, h = -1;
    CHECK(!nds_remix::active());
    CHECK(nds_remix::process(0, {picture.data(), kW, kH}, &w, &h) == nullptr);
    CHECK(nds_remix::process(1, {picture.data(), kW, kH}, &w, &h) == nullptr);
    CHECK(w == -1 && h == -1);
    nds_remix::shutdown();
    CHECK(picture == before);
    CHECK(g_spy.created == 0 && g_spy.destroyed == 0 && g_spy.frames.empty());
    CHECK(stderr_text().empty());
}

void test_two_screens() {
    char error[128] = "x";
    CHECK(nds_remix::activate_package("ABCD", "Test Game", "/packages/test", error, sizeof(error)) ==
          RRMX_STATUS_OK);
    CHECK(error[0] == '\0');
    CHECK(nds_remix::active());
    // One context per LCD, both from the same package.
    CHECK(g_spy.created == 2 && g_spy.live == 2);
    for (std::size_t i = 0; i < g_spy.descs.size(); ++i) {
        const RrmxCreateDesc& desc = g_spy.descs[i];
        CHECK(desc.api_version == RECOMP_REMIX_API_VERSION);
        CHECK(desc.mode == RECOMP_REMIX_MODE_3D);
        CHECK(desc.preferred_backend == RRMX_BACKEND_AUTO);
        CHECK(desc.engine && std::string(desc.engine) == "ndsrecomp");
        CHECK(desc.platform && std::string(desc.platform) == "nds");
        CHECK(desc.game_id && std::string(desc.game_id) == "ABCD");
        CHECK(desc.display_name && std::string(desc.display_name) == "Test Game");
        CHECK(desc.entry_file && std::string(desc.entry_file) == "remix.json");
        CHECK(g_spy.roots[i] == "/packages/test");
    }

    const auto top = test_picture(kW, kH, 11), bottom = test_picture(kW, kH, 22);
    const auto top_before = top, bottom_before = bottom;
    int w = 0, h = 0;
    const std::uint32_t* out_top = nds_remix::process(0, {top.data(), kW, kH}, &w, &h);
    CHECK(out_top && w == kW && h == kH);
    std::vector<std::uint32_t> kept_top;
    if (out_top) kept_top.assign(out_top, out_top + std::size_t(kW) * kH);
    const std::uint32_t* out_bottom = nds_remix::process(1, {bottom.data(), kW, kH}, &w, &h);
    CHECK(out_bottom && w == kW && h == kH);
    // The input pictures are never modified.
    CHECK(top == top_before && bottom == bottom_before);
    // Each screen went to its own context, as a plain opaque frame.
    CHECK(g_spy.frames.size() == 2);
    if (g_spy.frames.size() == 2) {
        CHECK(g_spy.frames[0].context == 1 && g_spy.frames[1].context == 2);
        for (int screen = 0; screen < 2; ++screen) {
            const Frame& frame = g_spy.frames[screen];
            const auto& source = screen ? bottom : top;
            CHECK(frame.width == kW && frame.height == kH && frame.stride == std::size_t(kW));
            CHECK(flat(frame));  // no layer words: nothing looks far away
            bool same = frame.pixels.size() == source.size();
            for (std::size_t i = 0; same && i < source.size(); ++i)
                same = frame.pixels[i] == (0xff000000u | source[i]);
            CHECK(same);
        }
    }
    // The in-place result comes back, and the top result outlives the bottom call.
    bool inverted = out_top && out_bottom;
    for (std::size_t i = 0; inverted && i < top.size(); ++i)
        inverted = out_top[i] == (0xff000000u | (~top[i] & 0x00ffffffu)) &&
                   kept_top[i] == out_top[i] &&
                   out_bottom[i] == (0xff000000u | (~bottom[i] & 0x00ffffffu));
    CHECK(inverted);
    CHECK(g_spy.lists_2d == 0);
    // Bad arguments are refused before the core sees them.
    CHECK(nds_remix::process(2, {top.data(), kW, kH}, &w, &h) == nullptr);
    CHECK(nds_remix::process(-1, {top.data(), kW, kH}, &w, &h) == nullptr);
    CHECK(nds_remix::process(0, {nullptr, kW, kH}, &w, &h) == nullptr);
    CHECK(nds_remix::process(0, {top.data(), 0, kH}, &w, &h) == nullptr);
    CHECK(nds_remix::process(0, {top.data(), kW, RECOMP_REMIX_MAX_OUTPUT_DIM + 1}, &w, &h) == nullptr);
    CHECK(g_spy.frames.size() == 2);
    CHECK(stderr_text().empty());
}

// A widened LCD or any other size is a plain frame too, with depth of its size.
void test_other_sizes_and_scaling() {
    g_spy.frames.clear();
    const int wide = 448;
    const auto picture = test_picture(wide, kH, 33);
    int w = 0, h = 0;
    g_spy.scale = 3;
    g_spy.translucent_output = true;
    const std::uint32_t* out = nds_remix::process(0, {picture.data(), wide, kH}, &w, &h);
    CHECK(out && w == wide * 3 && h == kH * 3);
    CHECK(g_spy.frames.size() == 1 && g_spy.frames[0].width == wide &&
          g_spy.frames[0].stride == std::size_t(wide) && flat(g_spy.frames[0]));
    bool scaled = out != nullptr;
    for (int y = 0; scaled && y < h; ++y)
        for (int x = 0; scaled && x < w; ++x)
            scaled = out[std::size_t(y) * w + x] ==
                     (0xff000000u | picture[std::size_t(y / 3) * wide + x / 3]);
    // Same colours as the core produced, and opaque even though the core's were not.
    CHECK(scaled);
    // The other screen keeps its own size and its own context.
    const auto small = test_picture(kW, kH, 44);
    out = nds_remix::process(1, {small.data(), kW, kH}, &w, &h);
    CHECK(out && w == kW * 3 && h == kH * 3);
    CHECK(g_spy.frames.size() == 2 && g_spy.frames[1].context == 2 && flat(g_spy.frames[1]));
    g_spy.scale = 1;
    out = nds_remix::process(0, {small.data(), kW, kH}, &w, &h);
    CHECK(out && w == kW && h == kH);
    CHECK(out && (out[0] >> 24) == 0xffu);
    g_spy.translucent_output = false;
    CHECK(g_spy.lists_2d == 0);
    CHECK(stderr_text().empty());
}

// A polygon from W = w0 to W = w1 under the projection Z = p*W + q.
nds_remix::ClipSpan span(double p, double q, int w0, int w1) {
    return {w0, int(std::lround(p * w0 + q)), w1, int(std::lround(p * w1 + q))};
}

bool near_to(float value, float expected, float tolerance) {
    return std::fabs(value - expected) <= tolerance;
}

void test_depth_scale() {
    using namespace nds_remix;
    // A projection with near 0.1 and far 20 (20.12 units), most of the scene in it,
    // and a few polygons of another projection.
    const double n = 409.6, f = 81920, p = (f + n) / (f - n), q = -2 * f * n / (f - n);
    std::vector<ClipSpan> spans;
    for (int i = 0; i < 60; ++i) spans.push_back(span(p, q, 1000 + i * 200, 3000 + i * 1300));
    for (int i = 0; i < 9; ++i) spans.push_back(span(1.3, -90, 500 + i * 10, 900 + i * 40));
    DepthScale z = fit_depth_scale(spans, false);
    CHECK(z.valid && !z.w_buffer);
    CHECK(near_to(z.near_w, 409.6f, 20.0f));
    CHECK(near_to(z.far_w, 81920.0f, 1600.0f));  // the far plane, not twice the scene
    // Both ways the DS stores depth give the same distance back.
    DepthScale w = z;
    w.w_buffer = true;
    for (int distance : {2000, 10000, 40000, 75000}) {
        const double ndc = (p * distance + q) / distance;
        const auto raw = std::uint32_t((ndc * 16384.0 + 16383.0) * 512.0);
        CHECK(near_to(depth_01(raw, z), depth_01(std::uint32_t(distance), w), 0.03f));
    }
    CHECK(depth_01(0, w) == 0.0f && depth_01(0xffffff, w) == 1.0f && depth_01(0xffffff, z) == 1.0f);

    // No usable far plane and a sky dome far behind the world: the world keeps
    // its contrast and the dome is at the far end.
    spans.clear();
    for (int i = 0; i < 90; ++i) spans.push_back(span(1.0, -512, 4000 + i * 100, 10000 + i * 3000));
    for (int i = 0; i < 20; ++i) spans.push_back(span(1.0, -512, 6000000, 9000000 + i * 200000));
    const DepthScale sky = fit_depth_scale(spans, true);
    CHECK(sky.valid && near_to(sky.near_w, 256.0f, 1.0f));
    CHECK(near_to(sky.far_w, 2.0f * (10000 + 89 * 3000), 1.0f));
    CHECK(depth_01(9000000, sky) == 1.0f);
    CHECK(depth_01(277000, sky) > 0.45f && depth_01(277000, sky) < 0.55f);

    // The far distance follows the scene without jumps, except to a new scene.
    DepthScale more = sky;
    more.far_w = sky.far_w * 1.5f;
    DepthScale held = settle(sky, more);
    CHECK(held.far_w > sky.far_w && held.far_w < sky.far_w * 1.03f);
    for (int i = 0; i < 200; ++i) held = settle(held, more);
    CHECK(near_to(held.far_w, more.far_w, more.far_w * 0.001f));
    more.far_w = sky.far_w * 9.0f;
    CHECK(settle(sky, more).far_w == more.far_w);
    CHECK(settle(DepthScale{}, sky).far_w == sky.far_w);

    // Nothing to learn from: no scale, and the picture is submitted flat.
    CHECK(!fit_depth_scale({}, false).valid);
    CHECK(!fit_depth_scale({{4096, 100, 4096, 100}, {4096, 7, 4096, 7}}, false).valid);
}

// Depth and mask come from the layer words and belong to the picture they came with.
void test_scene() {
    using namespace nds_remix;
    g_spy.frames.clear();
    const auto top = test_picture(kW, kH, 51), bottom = test_picture(kW, kH, 52);
    const DepthScale scale{true, true, 1.0f, -512.0f, 256.0f, 100256.0f};
    std::vector<std::uint32_t> words(top.size());
    // Rows 0..63 HUD, 64..127 the scene getting farther, the rest open sky.
    const auto fill = [&](std::uint32_t shift) {
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x)
                words[std::size_t(y) * kW + x] = y < 64 ? kLayerOverlay
                    : y < 128 ? 256u + shift + std::uint32_t(x) * 100u : kLayerBehind;
    };
    fill(0);
    Picture source[2]{{top.data(), kW, kH, words.data(), scale}, {bottom.data(), kW, kH}};
    Picture shown[2];
    process_screens(source, shown);
    CHECK(g_spy.frames.size() == 2);
    const auto scene = [&](const Frame& frame, std::uint32_t shift) {
        if (!matched(frame) || frame.submit.mask.size() != frame.submit.depth.size()) return false;
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                const std::size_t i = std::size_t(y) * kW + x;
                const float depth = y < 64 ? 0.0f : y < 128 ? (shift + x * 100.0f) / 100000.0f : 1.0f;
                if (!near_to(frame.submit.depth[i], depth, 0.0001f)) return false;
                if ((frame.submit.mask[i] >> 24 != 0) != (y < 64)) return false;
            }
        return true;
    };
    if (g_spy.frames.size() == 2) {
        CHECK(scene(g_spy.frames[0], 0));
        CHECK(flat(g_spy.frames[1]));
    }
    // The remixed picture carries no words of its own.
    CHECK(shown[0].layers == nullptr && shown[1].layers == nullptr);

    // The next picture gets its own depth, and the 3D scene may change screens.
    fill(5000);
    Picture swapped[2]{{top.data(), kW, kH}, {bottom.data(), kW, kH, words.data(), scale}};
    process_screens(swapped, shown);
    CHECK(g_spy.frames.size() == 4);
    if (g_spy.frames.size() == 4) {
        CHECK(flat(g_spy.frames[2]));
        CHECK(g_spy.frames[3].context == 2 && scene(g_spy.frames[3], 5000));
    }

    // An HD picture: every pixel gets its own depth, and the result is opaque.
    {
        const int width = 1024, height = 767;
        const auto picture = test_picture(width, height, 53);
        std::vector<std::uint32_t> large(picture.size());
        for (std::size_t i = 0; i < large.size(); ++i)
            large[i] = i % 7 == 0 ? kLayerOverlay : i % 5 == 0 ? kLayerBehind : 256u + std::uint32_t(i % 100000);
        int w = 0, h = 0;
        g_spy.translucent_output = true;
        const std::uint32_t* out = process(0, {picture.data(), width, height, large.data(), scale}, &w, &h);
        g_spy.translucent_output = false;
        CHECK(out && w == width && h == height);
        const Frame& frame = g_spy.frames.back();
        bool good = out && matched(frame) && frame.submit.mask.size() == large.size();
        for (std::size_t i = 0; good && i < large.size(); ++i) {
            const float depth = i % 7 == 0 ? 0.0f : i % 5 == 0 ? 1.0f : float(i % 100000) / 100000.0f;
            good = near_to(frame.submit.depth[i], depth, 0.0001f) &&
                   (frame.submit.mask[i] != 0) == (i % 7 == 0) && (out[i] >> 24) == 0xffu;
        }
        CHECK(good);
    }

    // 2D only, an unknown projection or no words at all: flat, never fogged.
    int w = 0, h = 0;
    g_spy.frames.clear();
    std::vector<std::uint32_t> only_2d(top.size(), kLayerBehind);
    for (std::size_t i = 0; i < only_2d.size(); i += 3) only_2d[i] = kLayerOverlay;
    CHECK(process(0, {top.data(), kW, kH, only_2d.data(), scale}, &w, &h) != nullptr);
    CHECK(process(0, {top.data(), kW, kH, words.data(), DepthScale{}}, &w, &h) != nullptr);
    CHECK(process(0, {top.data(), kW, kH, nullptr, scale}, &w, &h) != nullptr);
    CHECK(g_spy.frames.size() == 3);
    for (const Frame& frame : g_spy.frames) CHECK(flat(frame));
    CHECK(g_spy.lists_2d == 0);
    CHECK(stderr_text().empty());
}

// A remix.json in the sandbox; the recording core never reads it.
std::string package(const char* name, const std::string& json) {
    const auto root = sandbox() / name;
    std::filesystem::create_directories(root);
    std::ofstream(root / "remix.json", std::ios::binary) << json;
    return root.string();
}

void test_draws_still() {
    using nds_remix::draws_still;
    CHECK(draws_still(R"({"schema_version": 1, "name": "a \"b\": c", "game_id": "ABCD",
        "overrides": [{"target_path": "world/atmosphere", "hd_scale": 2, "bloom_strength": 0.5}]})"));
    // Documented to move, whatever the value is.
    for (const char* key : {"mist_opacity", "mist_color", "weather", "particles_enabled",
                            "cloud_shadow_speed", "haze_opacity", "archetype", "projection"})
        CHECK(!draws_still(std::string("{\"schema_version\": 1, \"overrides\": [{\"") + key + "\" : 0}]}"));
    // Anything this list does not know, and anything it cannot read.
    CHECK(!draws_still(R"({"schema_version": 1, "sparkle": 1})"));
    CHECK(!draws_still(R"({"schema_version": 1, "m\u0069st_opacity": 1})"));
    CHECK(!draws_still(R"({"schema_version": 1, "name": "open)"));
    CHECK(!draws_still("") && !draws_still("{}"));
}

// An unchanged picture is not sent again, but only when nothing in the package
// can move, and any change of picture, layers or scale is sent.
void test_reuse() {
    using namespace nds_remix;
    const std::string still = package("still", R"({"schema_version": 1, "overrides": [{"exposure": 1.1}]})");
    const std::string moving = package("moving", R"({"schema_version": 1, "overrides": [{"mist_opacity": 0.2}]})");
    auto top = test_picture(kW, kH, 71);
    const auto bottom = test_picture(kW, kH, 72);
    std::vector<std::uint32_t> words(top.size(), 5000u);
    DepthScale scale{true, true, 1.0f, -512.0f, 256.0f, 100256.0f};
    Picture source[2]{{top.data(), kW, kH, words.data(), scale}, {bottom.data(), kW, kH}}, shown[2];

    CHECK(activate_package("ABCD", "Test Game", moving.c_str(), nullptr, 0) == RRMX_STATUS_OK);
    g_spy.frames.clear();
    process_screens(source, shown);
    const std::uint64_t first = shown[0].serial;
    process_screens(source, shown);
    CHECK(g_spy.frames.size() == 4);
    CHECK(first && shown[0].serial && shown[0].serial != first);

    CHECK(activate_package("ABCD", "Test Game", still.c_str(), nullptr, 0) == RRMX_STATUS_OK);
    g_spy.frames.clear();
    process_screens(source, shown);
    CHECK(g_spy.frames.size() == 2);
    const Picture kept[2]{shown[0], shown[1]};
    CHECK(kept[0].serial != first);  // never the number of an earlier package
    const std::vector<std::uint32_t> pixels(shown[0].pixels, shown[0].pixels + top.size());
    process_screens(source, shown);
    CHECK(g_spy.frames.size() == 2);
    for (int screen = 0; screen < 2; ++screen)
        CHECK(shown[screen].pixels == kept[screen].pixels && shown[screen].serial == kept[screen].serial &&
              shown[screen].width == kW && shown[screen].height == kH);
    CHECK(std::equal(pixels.begin(), pixels.end(), shown[0].pixels));
    // One pixel, one word, the scale and the presence of layers all count.
    std::size_t expected = 2;
    const auto sent = [&] {
        process_screens(source, shown);
        const bool one = g_spy.frames.size() == ++expected && g_spy.frames.back().context % 2 == 1;
        process_screens(source, shown);
        return one && g_spy.frames.size() == expected;
    };
    top.back() ^= 1u;
    CHECK(sent());
    words[777] = kLayerOverlay;
    CHECK(sent());
    source[0].scale.far_w += 1.0f;
    CHECK(sent());
    source[0].layers = nullptr;
    CHECK(sent());
    // A declined frame leaves nothing to reuse.
    g_spy.decline = true;
    top[0] ^= 1u;
    process_screens(source, shown);
    CHECK(shown[0].pixels == top.data() && shown[0].serial == 0);
    g_spy.decline = false;
    process_screens(source, shown);
    CHECK(g_spy.frames.size() == expected + 2 && shown[0].pixels != top.data());
    CHECK(activate_package("ABCD", "Test Game", "/packages/test", nullptr, 0) == RRMX_STATUS_OK);
}

// The screen the GPU still works on is asked for last, and only once.
void test_late_screen() {
    using namespace nds_remix;
    const auto top = test_picture(kW, kH, 81), bottom = test_picture(kW, kH, 82);
    for (int late = 0; late < 2; ++late) {
        g_spy.frames.clear();
        Picture source[2]{{top.data(), kW, kH}, {bottom.data(), kW, kH}}, shown[2];
        const std::uint32_t* const pixels = source[late].pixels;
        source[late].pixels = nullptr;
        std::size_t before = 9;
        CHECK(process_screens(source, shown, late, [&](Picture& picture) {
            before = g_spy.frames.size();
            picture.pixels = pixels;
            return true;
        }));
        CHECK(before == 1 && g_spy.frames.size() == 2);
        CHECK(shown[0].serial && shown[1].serial);
        CHECK(!process_screens(source, shown, late, [](Picture&) { return false; }));
        CHECK(g_spy.frames.size() == 3);
    }
}

void test_workers() {
    nds_remix::Workers workers;
    for (std::size_t count : {std::size_t(0), std::size_t(1), std::size_t(7), std::size_t(100001)})
        for (int round = 0; round < 200; ++round) {
            std::vector<std::uint8_t> seen(count);
            workers.run(count, 2, [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) ++seen[i];
            });
            CHECK(std::size_t(std::count(seen.begin(), seen.end(), 1)) == count);
        }
    workers.stop();
    workers.stop();
    std::atomic<std::size_t> sum{0};
    workers.run(1000, 1, [&](std::size_t begin, std::size_t end) { sum += end - begin; });
    CHECK(sum == 1000);
}

void test_reactivation_and_version() {
    const int destroyed = g_spy.destroyed;
    CHECK(nds_remix::activate_package("ABCD", nullptr, "/packages/other", nullptr, 0) == RRMX_STATUS_OK);
    // The old pair is destroyed before the new pair exists.
    CHECK(g_spy.destroyed == destroyed + 2 && g_spy.created == 4 && g_spy.live == 2);
    CHECK(g_spy.roots.back() == "/packages/other");
    // With no display name the game id stands in.
    CHECK(std::string(g_spy.descs.back().display_name) == "ABCD");
    char text[64] = {0};
    const char* version = nds_remix::format_build_version("1.2.3", text, sizeof(text));
    CHECK(version == text && std::string(text) == "1.2.3+remix-spy-1");
    CHECK(std::string(nds_remix::format_build_version(nullptr, text, sizeof(text))) == "dev+remix-spy-1");
    const char* base = "1.2.3";
    CHECK(nds_remix::format_build_version(base, nullptr, 0) == base);
}

// The second screen loses the GPU after the first was already remixed.
void test_device_loss() {
    const std::size_t lines = line_count(stderr_text());
    const int created = g_spy.created;
    g_spy.frames.clear();
    g_spy.destroy_order.clear();
    g_spy.lose_device_context = created;  // the bottom screen's context
    const auto top = test_picture(kW, kH, 55), bottom = test_picture(kW, kH, 66);
    const auto bottom_before = bottom;
    int w = 0, h = 0;
    CHECK(nds_remix::process(0, {top.data(), kW, kH}, &w, &h) != nullptr);
    CHECK(nds_remix::process(1, {bottom.data(), kW, kH}, &w, &h) == nullptr);
    CHECK(bottom == bottom_before);
    // Both screens drop together, and the contexts are really gone.
    CHECK(!nds_remix::active());
    CHECK(g_spy.live == 0 && g_spy.destroy_order.size() == 2);
    std::string log = stderr_text();
    CHECK(line_count(log) == lines + 1);
    CHECK(count_of(log, "[nds_remix] Visual Remix disabled after GPU device loss. Running normally.\n") == 1);
    // Play continues: later frames pass through untouched and reach no core.
    const std::size_t frames = g_spy.frames.size();
    for (int n = 0; n < 3; ++n) {
        CHECK(nds_remix::process(0, {top.data(), kW, kH}, &w, &h) == nullptr);
        CHECK(nds_remix::process(1, {bottom.data(), kW, kH}, &w, &h) == nullptr);
    }
    nds_remix::shutdown();
    CHECK(g_spy.frames.size() == frames);
    CHECK(g_spy.calls_after_destroy == 0);
    CHECK(g_spy.created == created);
    log = stderr_text();
    CHECK(line_count(log) == lines + 1);
    g_spy.lose_device_context = 0;
    g_spy.device_lost = false;
}

// What the presenter calls: both screens in, what to show for each out.
void test_screen_pair() {
    CHECK(nds_remix::activate_package("ABCD", "Test Game", "/packages/test", nullptr, 0) == RRMX_STATUS_OK);
    const auto top = test_picture(kW, kH, 91), bottom = test_picture(kW, kH, 92);
    const nds_remix::Picture source[2]{{top.data(), kW, kH}, {bottom.data(), kW, kH}};
    nds_remix::Picture shown[2];
    g_spy.scale = 2;
    nds_remix::process_screens(source, shown);
    CHECK(shown[0].pixels && shown[0].pixels != top.data() && shown[0].width == kW * 2 && shown[0].height == kH * 2);
    CHECK(shown[1].pixels && shown[1].pixels != bottom.data() && shown[1].width == kW * 2 && shown[1].height == kH * 2);
    CHECK(shown[0].pixels != shown[1].pixels);
    // The bottom screen loses the GPU after the top was remixed: this present
    // shows both source pictures, not one remixed and one plain.
    g_spy.lose_device_context = g_spy.created;
    nds_remix::process_screens(source, shown);
    g_spy.lose_device_context = 0;
    g_spy.device_lost = false;
    g_spy.scale = 1;
    CHECK(!nds_remix::active());
    for (int screen = 0; screen < 2; ++screen)
        CHECK(shown[screen].pixels == source[screen].pixels && shown[screen].width == kW &&
              shown[screen].height == kH);
    // Idle: the source pictures come straight back.
    nds_remix::Picture idle[2];
    nds_remix::process_screens(source, idle);
    CHECK(idle[0].pixels == top.data() && idle[1].pixels == bottom.data());
}

// A frame the core declines without losing the device is simply not remixed.
void test_declined_frame() {
    const std::size_t lines = line_count(stderr_text());
    CHECK(nds_remix::activate_package("ABCD", "Test Game", "/packages/test", nullptr, 0) == RRMX_STATUS_OK);
    const auto top = test_picture(kW, kH, 77);
    int w = 0, h = 0;
    g_spy.decline = true;
    CHECK(nds_remix::process(0, {top.data(), kW, kH}, &w, &h) == nullptr);
    g_spy.decline = false;
    CHECK(nds_remix::active() && g_spy.live == 2);
    CHECK(nds_remix::process(0, {top.data(), kW, kH}, &w, &h) != nullptr);
    CHECK(line_count(stderr_text()) == lines);
}

// The second context cannot be made: the first one must not stay behind.
void test_half_failure() {
    const std::size_t lines = line_count(stderr_text());
    nds_remix::shutdown();
    const int created = g_spy.created, destroyed = g_spy.destroyed;
    g_spy.fail_create_at = created + 2;
    char error[128] = {0};
    CHECK(nds_remix::activate_package("ABCD", "Test Game", "/packages/test", error, sizeof(error)) ==
          RRMX_STATUS_PACKAGE_INVALID);
    g_spy.fail_create_at = 0;
    CHECK(std::string(error) == "spy refused this package");
    CHECK(!nds_remix::active());
    CHECK(g_spy.created == created + 2 && g_spy.destroyed == destroyed + 1 && g_spy.live == 0);
    const std::string log = stderr_text();
    CHECK(line_count(log) == lines + 1);
    CHECK(count_of(log, "[nds_remix] package disabled: spy refused this package\n") == 1);
    const auto top = test_picture(kW, kH, 88);
    int w = 0, h = 0;
    CHECK(nds_remix::process(0, {top.data(), kW, kH}, &w, &h) == nullptr);
    // No package root at all is refused without asking the core.
    CHECK(nds_remix::activate_package("ABCD", "Test Game", "", error, sizeof(error)) ==
          RRMX_STATUS_INVALID_ARGUMENT);
    CHECK(g_spy.created == created + 2);
}

void test_shutdown() {
    CHECK(nds_remix::activate_package("ABCD", "Test Game", "/packages/test", nullptr, 0) == RRMX_STATUS_OK);
    const int destroyed = g_spy.destroyed;
    nds_remix::shutdown();
    CHECK(!nds_remix::active());
    CHECK(g_spy.destroyed == destroyed + 2 && g_spy.live == 0);
    nds_remix::shutdown();
    CHECK(g_spy.destroyed == destroyed + 2);
    CHECK(g_spy.calls_after_destroy == 0);
}

}  // namespace

int main() {
    if (!capture_stderr()) return 2;
    test_inactive();
    test_two_screens();
    test_other_sizes_and_scaling();
    test_depth_scale();
    test_scene();
    test_draws_still();
    test_workers();
    test_reactivation_and_version();
    test_device_loss();
    test_screen_pair();
    test_declined_frame();
    test_reuse();
    test_late_screen();
    test_half_failure();
    test_shutdown();
    return finish("visual_remix_capture_test");
}
