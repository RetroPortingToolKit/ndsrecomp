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

#include <atomic>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

static_assert(RECOMP_REMIX_API_VERSION_MAJOR == 1u && RECOMP_REMIX_API_VERSION_MINOR == 0u,
              "nds_remix.cpp requires recomp-remix-api v1.0.x");

namespace nds_remix {
namespace {

constexpr char kLossNotice[] = "Visual Remix disabled after GPU device loss.";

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
    }
}

// Depth and HUD mask of one picture. A picture without a 3D scene is flat:
// depth 0 everywhere and no mask, so nothing in it looks far away.
void submit_layers(State& s, int screen, RrmxContext* ctx, const Picture& source,
                   std::size_t count) {
    std::vector<float>& depth = s.depth[screen];
    std::vector<std::uint32_t>& mask = s.mask[screen];
    bool scene = false;
    if (source.layers && source.scale.valid)
        for (std::size_t i = 0; i < count && !scene; ++i)
            scene = source.layers[i] < kLayerOverlay;
    if (scene) {
        depth.resize(count);
        mask.resize(count);
        const DepthScale scale = source.scale;
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint32_t word = source.layers[i];
            const float shown = depth_01(word & 0x00ffffffu, scale);
            depth[i] = word < kLayerOverlay ? shown : word == kLayerOverlay ? 0.0f : 1.0f;
            mask[i] = word == kLayerOverlay ? 0xff000000u : 0u;
        }
    } else {
        depth.assign(count, 0.0f);
    }
    RrmxFrame3D frame{};
    frame.width = source.width;
    frame.height = source.height;
    frame.depth_01 = depth.data();
    frame.depth_stride_floats = std::size_t(source.width);
    frame.hud_mask_argb = scene ? mask.data() : nullptr;
    rrmx_api_submit_frame_3d(ctx, &frame);
}

}  // namespace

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
    s.live.store(true, std::memory_order_release);
    return RRMX_STATUS_OK;
}

bool active() noexcept {
    return state().live.load(std::memory_order_relaxed);
}

const std::uint32_t* process(int screen, const Picture& source, int* out_width, int* out_height) {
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
    // The core may change the base frame in place, so it gets a copy.
    std::vector<std::uint32_t>& frame = s.frame[screen];
    frame.resize(count);
    for (std::size_t i = 0; i < count; ++i) frame[i] = 0xff000000u | argb[i];
    // Every frame, so a picture never meets the depth of another one.
    submit_layers(s, screen, ctx, source, count);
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
    std::uint32_t alpha = 0xff000000u;
    for (std::size_t i = 0; i < out_count; ++i) alpha &= pixels[i];
    if (alpha != 0xff000000u) {
        std::vector<std::uint32_t>& output = s.output[screen];
        output.resize(out_count);
        for (std::size_t i = 0; i < out_count; ++i) output[i] = 0xff000000u | pixels[i];
        pixels = output.data();
    }
    *out_width = w;
    *out_height = h;
    return pixels;
}

void process_screens(const Picture source[kScreens], Picture shown[kScreens]) {
    for (int screen = 0; screen < kScreens; ++screen) {
        shown[screen] = source[screen];
        int width = 0, height = 0;
        if (const std::uint32_t* remixed = process(screen, source[screen], &width, &height))
            shown[screen] = Picture{remixed, width, height};
    }
    if (active()) return;
    for (int screen = 0; screen < kScreens; ++screen) shown[screen] = source[screen];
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
