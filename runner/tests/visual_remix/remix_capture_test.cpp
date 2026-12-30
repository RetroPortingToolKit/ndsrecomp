// What the Visual Remix adapter hands to a core, checked with a recording core
// defined here. The test links the adapter and nothing else of the runner: no
// 2D or 3D renderer, no bus, no scheduler. That it links at all shows the
// adapter reads no emulator state.
#include "nds_remix.h"

#include "recomp_remix_api.h"
#include "remix_test_support.h"

#include <cstring>
#include <string>
#include <vector>

using namespace remix_test;

// ---- recording core -------------------------------------------------------
struct RrmxContext {
    int id = 0;
    bool sprites_submitted = false, layers_submitted = false;
    std::vector<std::uint32_t> output;
    int out_w = 0, out_h = 0;
};

namespace {

struct Frame {
    int context = 0;
    int width = 0, height = 0;
    std::size_t stride = 0;
    bool lists_cleared = false;  // both lists were (NULL, 0) since the last frame
    std::vector<std::uint32_t> pixels;
};

struct Spy {
    int created = 0, destroyed = 0, live = 0;
    int fail_create_at = 0;        // 1-based create call that fails; 0 = never
    int lose_device_context = 0;   // context id whose next frame reports loss
    bool device_lost = false;
    bool decline = false;          // frames are declined, the device is fine
    int scale = 1;                 // 1 = change the base frame in place
    bool translucent_output = false;
    int nonempty_lists = 0, frames_3d = 0;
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
void rrmx_api_submit_layers_2d(RrmxContext* ctx, const RrmxLayer2D* layers, size_t count) {
    if (is_dead(ctx)) { ++g_spy.calls_after_destroy; return; }
    if (layers || count) ++g_spy.nonempty_lists;
    ctx->layers_submitted = true;
}
void rrmx_api_submit_sprites_2d(RrmxContext* ctx, const RrmxSprite2D* sprites, size_t count) {
    if (is_dead(ctx)) { ++g_spy.calls_after_destroy; return; }
    if (sprites || count) ++g_spy.nonempty_lists;
    ctx->sprites_submitted = true;
}
void rrmx_api_submit_frame_3d(RrmxContext* ctx, const RrmxFrame3D*) {
    if (is_dead(ctx)) { ++g_spy.calls_after_destroy; return; }
    ++g_spy.frames_3d;
}
bool rrmx_api_on_frame_argb(RrmxContext* ctx, uint32_t* pixels, size_t stride, int width, int height) {
    if (is_dead(ctx)) { ++g_spy.calls_after_destroy; return false; }
    Frame frame;
    frame.context = ctx->id;
    frame.width = width;
    frame.height = height;
    frame.stride = stride;
    frame.lists_cleared = ctx->sprites_submitted && ctx->layers_submitted;
    ctx->sprites_submitted = ctx->layers_submitted = false;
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

void test_inactive() {
    const auto picture = test_picture(kW, kH, 1);
    const auto before = picture;
    int w = -1, h = -1;
    CHECK(!nds_remix::active());
    CHECK(nds_remix::process(0, picture.data(), kW, kH, &w, &h) == nullptr);
    CHECK(nds_remix::process(1, picture.data(), kW, kH, &w, &h) == nullptr);
    CHECK(w == -1 && h == -1);
    nds_remix::note_gpu_presenter();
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
        CHECK(desc.mode == RECOMP_REMIX_MODE_2D);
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
    const std::uint32_t* out_top = nds_remix::process(0, top.data(), kW, kH, &w, &h);
    CHECK(out_top && w == kW && h == kH);
    std::vector<std::uint32_t> kept_top;
    if (out_top) kept_top.assign(out_top, out_top + std::size_t(kW) * kH);
    const std::uint32_t* out_bottom = nds_remix::process(1, bottom.data(), kW, kH, &w, &h);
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
            CHECK(frame.lists_cleared);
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
    CHECK(g_spy.nonempty_lists == 0 && g_spy.frames_3d == 0);
    // Bad arguments are refused before the core sees them.
    CHECK(nds_remix::process(2, top.data(), kW, kH, &w, &h) == nullptr);
    CHECK(nds_remix::process(-1, top.data(), kW, kH, &w, &h) == nullptr);
    CHECK(nds_remix::process(0, nullptr, kW, kH, &w, &h) == nullptr);
    CHECK(nds_remix::process(0, top.data(), 0, kH, &w, &h) == nullptr);
    CHECK(nds_remix::process(0, top.data(), kW, RECOMP_REMIX_MAX_OUTPUT_DIM + 1, &w, &h) == nullptr);
    CHECK(g_spy.frames.size() == 2);
    CHECK(stderr_text().empty());
}

// A widened LCD or any other size is a plain frame too, and the lists are
// cleared again so a core can never keep an old one.
void test_other_sizes_and_scaling() {
    g_spy.frames.clear();
    const int wide = 448;
    const auto picture = test_picture(wide, kH, 33);
    int w = 0, h = 0;
    g_spy.scale = 3;
    g_spy.translucent_output = true;
    const std::uint32_t* out = nds_remix::process(0, picture.data(), wide, kH, &w, &h);
    CHECK(out && w == wide * 3 && h == kH * 3);
    CHECK(g_spy.frames.size() == 1 && g_spy.frames[0].width == wide &&
          g_spy.frames[0].stride == std::size_t(wide) && g_spy.frames[0].lists_cleared);
    bool scaled = out != nullptr;
    for (int y = 0; scaled && y < h; ++y)
        for (int x = 0; scaled && x < w; ++x)
            scaled = out[std::size_t(y) * w + x] ==
                     (0xff000000u | picture[std::size_t(y / 3) * wide + x / 3]);
    // Same colours as the core produced, and opaque even though the core's were not.
    CHECK(scaled);
    // The other screen keeps its own size and its own context.
    const auto small = test_picture(kW, kH, 44);
    out = nds_remix::process(1, small.data(), kW, kH, &w, &h);
    CHECK(out && w == kW * 3 && h == kH * 3);
    CHECK(g_spy.frames.size() == 2 && g_spy.frames[1].context == 2 && g_spy.frames[1].lists_cleared);
    g_spy.scale = 1;
    out = nds_remix::process(0, small.data(), kW, kH, &w, &h);
    CHECK(out && w == kW && h == kH);
    CHECK(out && (out[0] >> 24) == 0xffu);
    g_spy.translucent_output = false;
    CHECK(g_spy.nonempty_lists == 0 && g_spy.frames_3d == 0);
    CHECK(stderr_text().empty());
}

void test_gpu_presenter_notice() {
    nds_remix::note_gpu_presenter();
    nds_remix::note_gpu_presenter();
    const std::string log = stderr_text();
    CHECK(line_count(log) == 1);
    CHECK(count_of(log, "[nds_remix] Visual Remix needs the software picture") == 1);
    CHECK(nds_remix::active());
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
    CHECK(nds_remix::process(0, top.data(), kW, kH, &w, &h) != nullptr);
    CHECK(nds_remix::process(1, bottom.data(), kW, kH, &w, &h) == nullptr);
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
        CHECK(nds_remix::process(0, top.data(), kW, kH, &w, &h) == nullptr);
        CHECK(nds_remix::process(1, bottom.data(), kW, kH, &w, &h) == nullptr);
    }
    nds_remix::note_gpu_presenter();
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
    CHECK(nds_remix::process(0, top.data(), kW, kH, &w, &h) == nullptr);
    g_spy.decline = false;
    CHECK(nds_remix::active() && g_spy.live == 2);
    CHECK(nds_remix::process(0, top.data(), kW, kH, &w, &h) != nullptr);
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
    CHECK(nds_remix::process(0, top.data(), kW, kH, &w, &h) == nullptr);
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
    test_gpu_presenter_notice();
    test_reactivation_and_version();
    test_device_loss();
    test_screen_pair();
    test_declined_frame();
    test_half_failure();
    test_shutdown();
    return finish("visual_remix_capture_test");
}
