// nds_remix.cpp -- optional Visual Remix presentation adapter.
//
// Hard rules enforced here:
//   - No dlopen / LoadLibrary, no plugin search path, no environment variable.
//   - Activated strictly by an enabled data-only mod package through the mod
//     runtime (nds_remix_mod.cpp).
//   - Presentation only, read-only inputs. Nothing here reads or writes guest
//     memory, advances a device, or is serialized. The adapter sees the
//     finished picture the presenter was about to show, and the layer words
//     the renderers recorded for it (remix_layers.h).
//   - With no remix package enabled: no probe, no log line, no allocation, and
//     process() is never reached past one null check.
#include "nds_remix.h"

#include "recomp_remix_api.h"
#include "remix_workers.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

static_assert(RECOMP_REMIX_API_VERSION_MAJOR == 1u && RECOMP_REMIX_API_VERSION_MINOR == 0u,
              "nds_remix.cpp requires recomp-remix-api v1.0.x");

namespace nds_remix {
namespace {

constexpr char kLossNotice[] = "Visual Remix disabled after GPU device loss.";

// Pixels from which a loop is split between threads.
constexpr std::size_t kLarge = 128u * 1024u;
constexpr std::uint32_t kOpaque = 0xff000000u;

// The last picture of one screen and what the core made of it.
struct Previous {
    bool usable = false;
    int width = 0, height = 0;
    bool has_layers = false;
    DepthScale scale{};
    std::vector<std::uint32_t> pixels, layers;
    const std::uint32_t* result = nullptr;
    int result_width = 0, result_height = 0;
};

struct State {
    // Set while both screens have a context. Read without the lock by the
    // per-present check; everything else is guarded by `mutex`.
    std::atomic<bool> live{false};
    std::mutex mutex;
    RrmxContext* ctx[kScreens]{};
    std::vector<std::uint32_t> frame[kScreens];
    std::vector<std::uint32_t> output[kScreens];
    std::vector<float> depth[kScreens];
    std::vector<std::uint32_t> mask[kScreens];
    // Only filled while the package draws still pictures.
    bool still = false;
    Previous previous[kScreens];
    std::uint64_t serial[kScreens]{}, next_serial = 1;
    Workers workers;
};

State& state() {
    static State value;
    return value;
}

// Contexts first, then the host buffers they may still borrow.
void release_locked(State& s) {
    s.live.store(false, std::memory_order_release);
    for (RrmxContext*& ctx : s.ctx) {
        if (ctx) rrmx_api_destroy(ctx);
        ctx = nullptr;
    }
    for (int screen = 0; screen < kScreens; ++screen) {
        std::vector<std::uint32_t>().swap(s.frame[screen]);
        std::vector<std::uint32_t>().swap(s.output[screen]);
        std::vector<float>().swap(s.depth[screen]);
        std::vector<std::uint32_t>().swap(s.mask[screen]);
        s.previous[screen] = {};
    }
    s.still = false;
    s.workers.stop();
}

bool same_scale(const DepthScale& a, const DepthScale& b) {
    return a.valid == b.valid && a.w_buffer == b.w_buffer && a.p == b.p && a.q == b.q &&
           a.near_w == b.near_w && a.far_w == b.far_w;
}

// Everything the core would receive is what it received last time.
bool unchanged(State& s, const Previous& last, const Picture& source, std::size_t count) {
    if (!last.usable || last.width != source.width || last.height != source.height ||
        last.has_layers != (source.layers != nullptr) || !same_scale(last.scale, source.scale))
        return false;
    std::atomic<bool> same{true};
    s.workers.run(count, kLarge, [&](std::size_t begin, std::size_t end) {
        // In blocks, so a moving picture is recognized early.
        for (std::size_t i = begin; i < end && same.load(std::memory_order_relaxed);) {
            const std::size_t n = std::min<std::size_t>(4096, end - i);
            if (std::memcmp(source.pixels + i, last.pixels.data() + i, n * 4u) != 0 ||
                (source.layers && std::memcmp(source.layers + i, last.layers.data() + i, n * 4u) != 0))
                same.store(false, std::memory_order_relaxed);
            i += n;
        }
    });
    return same.load();
}

// Note the picture for the next comparison. The caller copies the pixels.
void remember(Previous& last, const Picture& source, std::size_t count) {
    last.usable = false;
    last.width = source.width;
    last.height = source.height;
    last.has_layers = source.layers != nullptr;
    last.scale = source.scale;
    last.pixels.resize(count);
    if (source.layers) last.layers.resize(count);
}

bool package_draws_still(const char* root) {
    const std::filesystem::path folder(reinterpret_cast<const char8_t*>(root));
    std::ifstream file(folder / "remix.json", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return !text.empty() && draws_still(text);
}

// Copies the picture, builds its depth and HUD mask, and submits those. A
// picture without a 3D scene is flat: depth 0 everywhere and no mask, so
// nothing in it looks far away. One pass, in blocks that stay in the cache.
void submit(State& s, int screen, RrmxContext* ctx, const Picture& source, std::size_t count) {
    std::vector<std::uint32_t>& pixels = s.frame[screen];
    std::vector<float>& depth = s.depth[screen];
    std::vector<std::uint32_t>& mask = s.mask[screen];
    Previous* const last = s.still ? &s.previous[screen] : nullptr;
    if (last) remember(*last, source, count);
    bool scene = false;
    if (source.layers && source.scale.valid)
        for (std::size_t i = 0; i < count && !scene; ++i)
            scene = source.layers[i] < kLayerOverlay;
    pixels.resize(count);
    depth.resize(count);
    if (scene) mask.resize(count);
    s.workers.run(count, kLarge, [&](std::size_t from, std::size_t to) {
        const DepthScale scale = source.scale;
        for (std::size_t begin = from; begin < to;) {
            const std::size_t end = std::min<std::size_t>(to, begin + 2048);
            const std::uint32_t* argb = source.pixels;
            const std::uint32_t* words = source.layers;
            if (last) {
                std::copy(argb + begin, argb + end, last->pixels.data() + begin);
                argb = last->pixels.data();
                if (words) {
                    std::copy(words + begin, words + end, last->layers.data() + begin);
                    words = last->layers.data();
                }
            }
            std::uint32_t* const to_pixels = pixels.data();
            for (std::size_t i = begin; i < end; ++i) to_pixels[i] = kOpaque | argb[i];
            float* const to_depth = depth.data();
            if (scene) {
                std::uint32_t* const to_mask = mask.data();
                for (std::size_t i = begin; i < end; ++i)
                    to_mask[i] = words[i] == kLayerOverlay ? kOpaque : 0u;
                for (std::size_t i = begin; i < end; ++i) {
                    const std::uint32_t word = words[i];
                    to_depth[i] = word < kLayerOverlay ? depth_01(word, scale)
                        : word == kLayerOverlay ? 0.0f : 1.0f;
                }
            } else {
                std::fill(to_depth + begin, to_depth + end, 0.0f);
            }
            begin = end;
        }
    });
    RrmxFrame3D frame{};
    frame.width = source.width;
    frame.height = source.height;
    frame.depth_01 = depth.data();
    frame.depth_stride_floats = std::size_t(source.width);
    frame.hud_mask_argb = scene ? mask.data() : nullptr;
    rrmx_api_submit_frame_3d(ctx, &frame);
}

}  // namespace

// The settings listed here are the ones recomp-remix-api's package format
// documents without any motion, for the 3D mode this adapter uses. The names
// decide, not the values: a setting that can move counts as moving even at 0.
bool draws_still(std::string_view json) {
    static constexpr std::string_view kStill[] = {
        "schema_version", "name", "game_id", "hud", "layer_ids", "rect", "widescreen_left_col",
        "widescreen_right_col", "overrides", "target_path", "node_path", "hd_scale",
        "gain_r", "gain_g", "gain_b", "albedo_color", "exposure", "ambient_darkness",
        "grade_tint", "grade_saturation", "grade_contrast", "sharpen", "vignette",
        "normal_strength", "ssao_radius", "ssao_strength", "rim_color", "rim_strength",
        "hud_x0", "hud_y0", "hud_x1", "hud_y1", "emissive", "emission_energy",
        "emissive_threshold", "bloom_strength", "glow", "fog_color", "fog_density", "fog_start",
        "fog_end", "horizon_color", "horizon_glow"};
    bool any = false;
    for (std::size_t at = 0; (at = json.find('"', at)) != json.npos;) {
        const std::size_t begin = ++at;
        while (at < json.size() && json[at] != '"') at += json[at] == '\\' ? 2 : 1;
        if (at >= json.size()) return false;
        const std::string_view text = json.substr(begin, at - begin);
        at = json.find_first_not_of(" \t\r\n", at + 1);
        if (at == json.npos) return false;
        if (json[at] != ':') continue;  // a value
        if (std::find(std::begin(kStill), std::end(kStill), text) == std::end(kStill)) return false;
        any = true;
    }
    return any;
}

void parallel(std::size_t count, const std::function<void(std::size_t, std::size_t)>& body) {
    if (active()) state().workers.run(count, 1, body);
    else body(0, count);
}

int activate_package(const char* game_id, const char* display_name,
                     const char* package_root, char* error, std::size_t error_cap) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    release_locked(s);
    if (error && error_cap) error[0] = '\0';
    if (!package_root || !*package_root) {
        if (error && error_cap) std::snprintf(error, error_cap, "missing remix package root");
        return RRMX_STATUS_INVALID_ARGUMENT;
    }
    RrmxCreateDesc desc{};
    desc.api_version = RECOMP_REMIX_API_VERSION;
    // The 3D engine can feed either screen and may switch while the game runs,
    // so both contexts take depth. A screen without 3D is submitted flat.
    desc.mode = RECOMP_REMIX_MODE_3D;
    desc.preferred_backend = RRMX_BACKEND_AUTO;
    desc.engine = "ndsrecomp";
    desc.platform = "nds";
    desc.game_id = game_id ? game_id : "";
    desc.display_name = (display_name && *display_name) ? display_name : desc.game_id;
    desc.package_root = package_root;
    desc.entry_file = "remix.json";

    for (int screen = 0; screen < kScreens; ++screen) {
        char local[256] = {0};
        RrmxContext* ctx = nullptr;
        const RrmxStatus status = rrmx_api_create(&desc, &ctx, local, sizeof(local));
        if (status == RRMX_STATUS_OK && ctx) {
            s.ctx[screen] = ctx;
            continue;
        }
        if (ctx) rrmx_api_destroy(ctx);
        // One screen without a remix is not a remix: drop the other one too.
        release_locked(s);
        const char* message = local[0] ? local : rrmx_api_status_message(status);
        if (error && error_cap) std::snprintf(error, error_cap, "%s", message);
        // Reached only with a remix package enabled. One line for the package.
        if (status == RRMX_STATUS_PLATFORM_UNSUPPORTED || status == RRMX_STATUS_CORE_ABSENT)
            std::fprintf(stderr, "[nds_remix] %s Running normally.\n", message);
        else
            std::fprintf(stderr, "[nds_remix] package disabled: %s\n", message);
        return status == RRMX_STATUS_OK ? int(RRMX_STATUS_INVALID_ARGUMENT) : int(status);
    }
    s.still = package_draws_still(package_root);
    s.live.store(true, std::memory_order_release);
    return RRMX_STATUS_OK;
}

bool active() noexcept {
    return state().live.load(std::memory_order_relaxed);
}

const std::uint32_t* process(int screen, const Picture& source, int* out_width, int* out_height,
                             std::uint64_t* out_serial) {
    State& s = state();
    const std::uint32_t* argb = source.pixels;
    const int width = source.width, height = source.height;
    if (!s.live.load(std::memory_order_relaxed)) return nullptr;
    if (screen < 0 || screen >= kScreens || !argb || !out_width || !out_height ||
        width <= 0 || height <= 0 ||
        width > RECOMP_REMIX_MAX_OUTPUT_DIM || height > RECOMP_REMIX_MAX_OUTPUT_DIM)
        return nullptr;
    std::lock_guard<std::mutex> lock(s.mutex);
    RrmxContext* ctx = s.ctx[screen];
    if (!ctx) return nullptr;
    const std::size_t count = std::size_t(width) * std::size_t(height);
    Previous& last = s.previous[screen];
    if (s.still && unchanged(s, last, source, count)) {
        *out_width = last.result_width;
        *out_height = last.result_height;
        if (out_serial) *out_serial = s.serial[screen];
        return last.result;
    }
    // Every frame, so a picture never meets the depth of another one. The core
    // may change the base frame in place, so it gets the copy made here.
    submit(s, screen, ctx, source, count);
    std::vector<std::uint32_t>& frame = s.frame[screen];
    if (!rrmx_api_on_frame_argb(ctx, frame.data(), std::size_t(width), width, height)) {
        if (std::strcmp(rrmx_api_active_backend_name(ctx), "none") == 0) {
            // The GPU went away. Both screens go back to the ordinary picture.
            release_locked(s);
            std::fprintf(stderr, "[nds_remix] %s Running normally.\n", kLossNotice);
        }
        return nullptr;
    }
    const std::uint32_t* pixels = nullptr;
    int w = 0, h = 0;
    if (!rrmx_api_get_output_frame_argb(ctx, &pixels, &w, &h, nullptr) || !pixels ||
        w <= 0 || h <= 0 || w > RECOMP_REMIX_MAX_OUTPUT_DIM || h > RECOMP_REMIX_MAX_OUTPUT_DIM) {
        // The core changed the base frame in place.
        pixels = frame.data();
        w = width;
        h = height;
    }
    const std::size_t out_count = std::size_t(w) * std::size_t(h);
    if (out_count > std::numeric_limits<std::size_t>::max() / sizeof(std::uint32_t)) return nullptr;
    // The presenter may blend a screen by its alpha, so the result has to be
    // opaque. A core that already returns it so needs no copy; its picture
    // stays valid until the next frame of this context.
    std::atomic<std::uint32_t> alpha{kOpaque};
    s.workers.run(out_count, kLarge, [&](std::size_t begin, std::size_t end) {
        std::uint32_t all = kOpaque;
        for (std::size_t i = begin; i < end; ++i) all &= pixels[i];
        alpha.fetch_and(all);
    });
    if (alpha.load() != kOpaque) {
        std::vector<std::uint32_t>& output = s.output[screen];
        output.resize(out_count);
        s.workers.run(out_count, kLarge, [&](std::size_t begin, std::size_t end) {
            std::uint32_t* const to = output.data();
            for (std::size_t i = begin; i < end; ++i) to[i] = kOpaque | pixels[i];
        });
        pixels = output.data();
    }
    s.serial[screen] = s.next_serial++;
    if (s.still) {
        last.result = pixels;
        last.result_width = w;
        last.result_height = h;
        last.usable = true;
    }
    if (out_serial) *out_serial = s.serial[screen];
    *out_width = w;
    *out_height = h;
    return pixels;
}

bool process_screens(const Picture source[kScreens], Picture shown[kScreens],
                     int late_screen, const LatePicture& late) {
    Picture picture[kScreens]{source[0], source[1]};
    const int first = late_screen == 0 ? 1 : 0;
    for (const int screen : {first, first ^ 1}) {
        if (screen == late_screen && late && !late(picture[screen])) return false;
        shown[screen] = picture[screen];
        int width = 0, height = 0;
        std::uint64_t serial = 0;
        if (const std::uint32_t* remixed = process(screen, picture[screen], &width, &height, &serial))
            shown[screen] = Picture{remixed, width, height, nullptr, {}, serial};
    }
    if (!active())
        for (int screen = 0; screen < kScreens; ++screen) shown[screen] = picture[screen];
    return true;
}

const char* format_build_version(const char* base, char* out, std::size_t cap) {
    RrmxBuildInfo info{};
    rrmx_api_get_build_info(&info);
    if (!info.core_present || !info.version_tag || !info.version_tag[0] || !out || cap == 0)
        return base;
    std::snprintf(out, cap, "%s+%s", (base && *base) ? base : "dev", info.version_tag);
    return out;
}

void shutdown() {
    State& s = state();
    // Contexts exist only while `live` is set, so there is nothing to free.
    if (!s.live.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(s.mutex);
    release_locked(s);
}

}  // namespace nds_remix
