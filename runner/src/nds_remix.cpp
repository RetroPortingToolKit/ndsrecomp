// nds_remix.cpp -- optional Visual Remix presentation adapter.
//
// Hard rules enforced here:
//   - No dlopen / LoadLibrary, no plugin search path, no environment variable.
//   - Activated strictly by an enabled data-only mod package through the mod
//     runtime (nds_remix_mod.cpp).
//   - Presentation only, read-only inputs. Nothing here reads or writes guest
//     memory, advances a device, or is serialized. The 2D and 3D renderers are
//     not observed at all: the adapter sees only the finished picture the
//     presenter was about to upload.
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
    bool gpu_notice_shown = false;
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
    }
    s.gpu_notice_shown = false;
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
    // Each LCD shows the composite of one DS 2D engine. The 3D engine only
    // ever reaches a screen as that engine's BG0, so a screen is a 2D picture.
    desc.mode = RECOMP_REMIX_MODE_2D;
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

const std::uint32_t* process(int screen, const std::uint32_t* argb, int width, int height,
                             int* out_width, int* out_height) {
    State& s = state();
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
    // Frame only. An empty list every frame, so the core never keeps a stale one.
    rrmx_api_submit_sprites_2d(ctx, nullptr, 0);
    rrmx_api_submit_layers_2d(ctx, nullptr, 0);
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
    std::vector<std::uint32_t>& output = s.output[screen];
    output.resize(out_count);
    // The presenter may blend a screen by its alpha, so the result stays opaque.
    for (std::size_t i = 0; i < out_count; ++i) output[i] = 0xff000000u | pixels[i];
    *out_width = w;
    *out_height = h;
    return output.data();
}

void process_screens(const Picture source[kScreens], Picture shown[kScreens]) {
    for (int screen = 0; screen < kScreens; ++screen) {
        shown[screen] = source[screen];
        int width = 0, height = 0;
        if (const std::uint32_t* remixed = process(screen, source[screen].pixels,
                source[screen].width, source[screen].height, &width, &height))
            shown[screen] = Picture{remixed, width, height};
    }
    if (active()) return;
    for (int screen = 0; screen < kScreens; ++screen) shown[screen] = source[screen];
}

void note_gpu_presenter() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.live.load(std::memory_order_relaxed) || s.gpu_notice_shown) return;
    s.gpu_notice_shown = true;
    std::fprintf(stderr, "[nds_remix] Visual Remix needs the software picture. This session "
                         "uses the SDL presenter, at native internal resolution.\n");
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
