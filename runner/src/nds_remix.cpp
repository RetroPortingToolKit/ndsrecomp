/* SPDX-License-Identifier: MIT
 * ndsrecomp desktop host adapter for the versioned 2D remix plugin ABI (recomp_remix_abi.h).
 *
 * Loads an optional dynamic plugin via dlopen / LoadLibraryA when configured via
 * RECOMP_REMIX_LIB=/path/to/plugin (or a colocated default plugin when enabled).
 * Covers NDS 2D Engine A and Engine B (BG0..BG3 + OBJ sprites) on both top and
 * bottom screens. Zero compile-time dependency: when inactive, every hook
 * reduces to a single null-pointer check.
 */
#include "nds_remix.h"

#include "gpu2d.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

void* g_remix_dl = nullptr;
RrmxPluginV1 g_remix_plugin{};
uint32_t g_remix_plugin_size = 0;
bool g_remix_plugin_loaded = false;
RrmxAbiContext* g_remix_ctx[2] = {nullptr, nullptr};
bool g_remix_screen_enabled[2] = {true, true};
bool g_remix_netplay_active = false;
char g_remix_game_id[128] = {};
char g_remix_display_name[128] = {};

std::vector<uint32_t> g_frame_argb[2];
std::vector<uint32_t> g_far_bg_composite[2];

bool file_exists(const char* path) {
    if (!path || !path[0]) return false;
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

bool resolve_plugin_lib(char* out_path, size_t cap) {
    const char* env_lib = std::getenv("RECOMP_REMIX_LIB");
    if (env_lib && env_lib[0]) {
        std::snprintf(out_path, cap, "%s", env_lib);
        return true;
    }
#if defined(_WIN32)
    static const char* kDefaultNames[] = {"recomp_remix_plugin.dll", "plugins\\recomp_remix_plugin.dll"};
#elif defined(__APPLE__)
    static const char* kDefaultNames[] = {"librecomp_remix_plugin.dylib", "plugins/librecomp_remix_plugin.dylib"};
#else
    static const char* kDefaultNames[] = {"librecomp_remix_plugin.so", "plugins/librecomp_remix_plugin.so"};
#endif
    for (const char* name : kDefaultNames) {
        if (file_exists(name)) {
            std::snprintf(out_path, cap, "%s", name);
            return true;
        }
    }
    return false;
}

bool resolve_config_path(int screen, char* out_path, size_t cap) {
    const char* screen_env = screen == 0 ? std::getenv("RECOMP_REMIX_CONFIG_TOP")
                                         : std::getenv("RECOMP_REMIX_CONFIG_BOTTOM");
    if (screen_env && screen_env[0]) {
        std::snprintf(out_path, cap, "%s", screen_env);
        return true;
    }
    const char* env_cfg = std::getenv("RECOMP_REMIX_CONFIG");
    if (env_cfg && env_cfg[0]) {
        std::snprintf(out_path, cap, "%s", env_cfg);
        return true;
    }
    if (!g_remix_game_id[0]) return false;
    static const char* kExts[] = {".remix.json"};
    static const char* kPrefixes[] = {"plugins/", "mods/visual-remix/", ""};
    char candidate[512];
    for (const char* prefix : kPrefixes) {
        for (const char* ext : kExts) {
            std::snprintf(candidate, sizeof(candidate), "%s%s%s", prefix, g_remix_game_id, ext);
            if (file_exists(candidate)) {
                std::snprintf(out_path, cap, "%s", candidate);
                return true;
            }
        }
    }
    return false;
}

bool should_enable(bool explicit_enable) {
    const char* en = std::getenv("RECOMP_REMIX_ENABLED");
    if (en && en[0]) return en[0] != '0';
    const char* env_lib = std::getenv("RECOMP_REMIX_LIB");
    if (env_lib && env_lib[0]) return true;
    return explicit_enable;
}

bool load_plugin(void) {
    if (g_remix_plugin_loaded) return true;
    char lib_path[1024];
    if (!resolve_plugin_lib(lib_path, sizeof(lib_path))) return false;

    std::memset(&g_remix_plugin, 0, sizeof(g_remix_plugin));
    g_remix_plugin.struct_size = static_cast<uint32_t>(sizeof(g_remix_plugin));
    RrmxAbiGetV1Fn get_fn = nullptr;
#if defined(_WIN32)
    HMODULE mod = LoadLibraryA(lib_path);
    if (!mod) {
        std::fprintf(stderr, "[nds_remix] LoadLibraryA failed for '%s'\n", lib_path);
        return false;
    }
    get_fn = reinterpret_cast<RrmxAbiGetV1Fn>(reinterpret_cast<void*>(GetProcAddress(mod, RRMX_ABI_ENTRYPOINT_NAME)));
    g_remix_dl = reinterpret_cast<void*>(mod);
#else
    void* mod = dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
    if (!mod) {
        std::fprintf(stderr, "[nds_remix] dlopen failed for '%s': %s\n", lib_path, dlerror());
        return false;
    }
    *reinterpret_cast<void**>(&get_fn) = dlsym(mod, RRMX_ABI_ENTRYPOINT_NAME);
    g_remix_dl = mod;
#endif
    if (!get_fn || !get_fn(&g_remix_plugin) ||
        g_remix_plugin.struct_size < RRMX_PLUGIN_V1_MIN_SIZE ||
        g_remix_plugin.abi_version != RRMX_ABI_VERSION ||
        (g_remix_plugin.supported_modes & RRMX_ABI_MODE_2D) == 0) {
        std::fprintf(stderr, "[nds_remix] invalid or incompatible remix plugin '%s'\n", lib_path);
#if defined(_WIN32)
        FreeLibrary(reinterpret_cast<HMODULE>(g_remix_dl));
#else
        dlclose(g_remix_dl);
#endif
        g_remix_dl = nullptr;
        std::memset(&g_remix_plugin, 0, sizeof(g_remix_plugin));
        g_remix_plugin_size = 0;
        return false;
    }
    g_remix_plugin_size = g_remix_plugin.struct_size;
    g_remix_plugin_loaded = true;
    return true;
}

void submit_screen_taps(int screen, int width, int height) {
    RrmxAbiContext* ctx = g_remix_ctx[screen & 1];
    if (!ctx) return;

    const NdsGpu2dRemixTap* tap = nds_gpu2d_remix_tap(screen & 1);
    if (!tap || !tap->valid || width != 256 || height != 192) {
        if (g_remix_plugin.submit_sprites_2d) {
            g_remix_plugin.submit_sprites_2d(ctx, nullptr, 0);
        }
        if (g_remix_plugin.submit_layers_2d) {
            g_remix_plugin.submit_layers_2d(ctx, nullptr, 0);
        }
        return;
    }

    if (g_remix_plugin.submit_sprites_2d) {
        RrmxAbiSprite2D out_sprites[RRMX_ABI_MAX_SPRITES];
        const size_t count = std::min<size_t>(tap->sprite_count, RRMX_ABI_MAX_SPRITES);
        for (size_t i = 0; i < count; ++i) {
            const NdsGpu2dRemixSprite& src = tap->sprites[i];
            RrmxAbiSprite2D& dst = out_sprites[i];
            std::memset(&dst, 0, sizeof(dst));
            dst.struct_size = static_cast<uint32_t>(sizeof(dst));
            dst.tile_id = src.tile_id;
            dst.palette_id = src.palette_id;
            dst.priority = src.priority;
            dst.x = src.x;
            dst.y = src.y;
            dst.w = src.w;
            dst.h = src.h;
            dst.hflip = src.hflip;
            dst.vflip = src.vflip;
            dst.is_hud = false;
            dst.hash64 = src.hash64;
            dst.pixels_argb = src.pixels;
        }
        g_remix_plugin.submit_sprites_2d(ctx, out_sprites, count);
    }

    if (g_remix_plugin.submit_layers_2d) {
        constexpr size_t kN = 256u * 192u;
        struct ActiveBg {
            int bg;
            int key;
            size_t opaque;
        };
        ActiveBg active[4];
        int active_count = 0;
        for (int bg = 0; bg < 4; ++bg) {
            if ((tap->dispcnt & (0x0100u << bg)) == 0) continue;
            const uint32_t* px = tap->layers[bg];
            size_t opq = 0;
            for (size_t i = 0; i < kN; ++i) {
                if ((px[i] >> 24) != 0) ++opq;
            }
            if (opq == 0) continue;
            const int prio = static_cast<int>(tap->bgcnt[bg] & 3u);
            active[active_count++] = {bg, prio * 4 + bg, opq};
        }

        std::sort(active, active + active_count, [](const ActiveBg& a, const ActiveBg& b) {
            return a.key < b.key;
        });

        int hud_bg = -1;
        int start_idx = 0;
        if (active_count >= 2 && (tap->bgcnt[active[0].bg] & 3u) == 0 &&
            active[0].opaque * 100u < kN * 28u) {
            hud_bg = active[0].bg;
            start_idx = 1;
        }

        const int near_bg = (start_idx < active_count) ? active[start_idx].bg : -1;
        const int far_count = active_count - (start_idx + 1);
        const uint32_t* far_ptr = nullptr;
        int far_bg_meta = -1;
        if (far_count == 1) {
            far_bg_meta = active[start_idx + 1].bg;
            far_ptr = tap->layers[far_bg_meta];
        } else if (far_count >= 2) {
            far_bg_meta = active[start_idx + 1].bg;
            auto& comp = g_far_bg_composite[screen & 1];
            comp.assign(kN, 0u);
            for (int k = active_count - 1; k >= start_idx + 1; --k) {
                const uint32_t* src = tap->layers[active[k].bg];
                for (size_t i = 0; i < kN; ++i) {
                    if ((src[i] >> 24) != 0) comp[i] = src[i];
                }
            }
            far_ptr = comp.data();
        }

        RrmxAbiLayer2D layers[RRMX_ABI_MAX_LAYERS];
        size_t count = 0;
        auto push_layer = [&](uint8_t layer_id, uint8_t z_plane, int scroll_bg, const uint32_t* px) {
            if (!px || count >= RRMX_ABI_MAX_LAYERS) return;
            RrmxAbiLayer2D* li = &layers[count++];
            std::memset(li, 0, sizeof(*li));
            li->struct_size = static_cast<uint32_t>(sizeof(*li));
            li->layer_id = layer_id;
            li->z_plane = z_plane;
            if (scroll_bg >= 0 && scroll_bg < 4) {
                li->scroll_x = tap->hofs[scroll_bg];
                li->scroll_y = tap->vofs[scroll_bg];
            }
            li->width = 256;
            li->height = 192;
            li->stride_pixels = 256;
            li->pixels_argb = px;
        };

        if (near_bg >= 0) push_layer(0, 2, near_bg, tap->layers[near_bg]);
        if (far_ptr) push_layer(1, 0, far_bg_meta, far_ptr);
        if (hud_bg >= 0) push_layer(2, 4, hud_bg, tap->layers[hud_bg]);
        push_layer(4, 3, -1, tap->layers[4]);

        g_remix_plugin.submit_layers_2d(ctx, layers, count);
    }
}

}  // namespace

extern "C" {

void nds_remix_init(const char* game_id, const char* display_name, bool enabled) {
    std::snprintf(g_remix_game_id, sizeof(g_remix_game_id), "%s", game_id ? game_id : "");
    std::snprintf(g_remix_display_name, sizeof(g_remix_display_name), "%s",
                  display_name ? display_name : "");
    if (g_remix_ctx[0] || g_remix_ctx[1] || !should_enable(enabled)) return;
    if (!load_plugin() || !g_remix_plugin.create_from_env) return;

    g_remix_screen_enabled[0] = true;
    g_remix_screen_enabled[1] = true;
    if (const char* sel = std::getenv("RECOMP_REMIX_NDS_SCREEN")) {
        if (std::strcmp(sel, "top") == 0) {
            g_remix_screen_enabled[0] = true;
            g_remix_screen_enabled[1] = false;
        } else if (std::strcmp(sel, "bottom") == 0) {
            g_remix_screen_enabled[0] = false;
            g_remix_screen_enabled[1] = true;
        }
    }

    bool any_started = false;
    for (int screen = 0; screen < 2; ++screen) {
        if (!g_remix_screen_enabled[screen]) continue;
        RrmxAbiConfig cfg{};
        cfg.struct_size = static_cast<uint32_t>(sizeof(cfg));
        cfg.abi_version = RRMX_ABI_VERSION;
        cfg.mode = RRMX_ABI_MODE_2D;
        cfg.engine = "ndsrecomp";
        cfg.platform = "nds";
        cfg.game_id = g_remix_game_id[0] ? g_remix_game_id : nullptr;
        cfg.display_name = g_remix_display_name[0] ? g_remix_display_name : nullptr;
        char resolved_cfg[1024];
        cfg.config_path = resolve_config_path(screen, resolved_cfg, sizeof(resolved_cfg))
                              ? resolved_cfg
                              : nullptr;
        cfg.allow_dev_control = false;
        cfg.port = 0;
        cfg.endpoint_file = nullptr;

        g_remix_ctx[screen] = g_remix_plugin.create_from_env(&cfg);
        if (g_remix_ctx[screen]) {
            any_started = true;
            if (g_remix_netplay_active &&
                g_remix_plugin_size >=
                    offsetof(RrmxPluginV1, set_netplay_active) +
                        sizeof(g_remix_plugin.set_netplay_active) &&
                g_remix_plugin.set_netplay_active) {
                g_remix_plugin.set_netplay_active(g_remix_ctx[screen], true);
            }
        }
    }
    if (any_started) {
        nds_gpu2d_set_remix_tap_enabled(true);
    }
}

bool nds_remix_is_active(void) {
    return g_remix_ctx[0] != nullptr || g_remix_ctx[1] != nullptr;
}

void nds_remix_poll(bool* paused_io) {
    if (!g_remix_plugin.poll) return;
    for (int screen = 0; screen < 2; ++screen) {
        if (!g_remix_ctx[screen]) continue;
        if (g_remix_netplay_active) {
            bool ignored = false;
            g_remix_plugin.poll(g_remix_ctx[screen], &ignored);
        } else {
            g_remix_plugin.poll(g_remix_ctx[screen], paused_io);
        }
    }
}

void nds_remix_set_netplay(bool active) {
    const bool changed = (g_remix_netplay_active != active);
    g_remix_netplay_active = active;
    if (!changed ||
        g_remix_plugin_size <
            offsetof(RrmxPluginV1, set_netplay_active) + sizeof(g_remix_plugin.set_netplay_active) ||
        !g_remix_plugin.set_netplay_active) {
        return;
    }
    for (int screen = 0; screen < 2; ++screen) {
        if (g_remix_ctx[screen]) {
            g_remix_plugin.set_netplay_active(g_remix_ctx[screen], active);
        }
    }
}

void nds_remix_on_screen(int screen, const uint32_t* pixels_argb, int width, int height) {
    const int s = screen & 1;
    RrmxAbiContext* ctx = g_remix_ctx[s];
    if (!ctx || !pixels_argb || width <= 0 || height <= 0 || !g_remix_plugin.on_frame_argb) return;
    const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (g_frame_argb[s].size() < n) g_frame_argb[s].resize(n);
    std::memcpy(g_frame_argb[s].data(), pixels_argb, n * sizeof(uint32_t));
    submit_screen_taps(s, width, height);
    g_remix_plugin.on_frame_argb(ctx, g_frame_argb[s].data(), static_cast<size_t>(width),
                                 width, height);
}

bool nds_remix_get_hd_screen(int screen, const uint32_t** out_pixels, int* out_width, int* out_height) {
    const int s = screen & 1;
    RrmxAbiContext* ctx = g_remix_ctx[s];
    if (!ctx || !g_remix_plugin.get_hd_frame_argb || !out_pixels || !out_width || !out_height) {
        return false;
    }
    return g_remix_plugin.get_hd_frame_argb(ctx, out_pixels, out_width, out_height, nullptr);
}

void nds_remix_shutdown(void) {
    nds_gpu2d_set_remix_tap_enabled(false);
    for (int screen = 0; screen < 2; ++screen) {
        if (g_remix_ctx[screen] && g_remix_plugin.destroy) {
            g_remix_plugin.destroy(g_remix_ctx[screen]);
        }
        g_remix_ctx[screen] = nullptr;
        g_frame_argb[screen].clear();
        g_far_bg_composite[screen].clear();
    }
    if (g_remix_dl) {
#if defined(_WIN32)
        FreeLibrary(reinterpret_cast<HMODULE>(g_remix_dl));
#else
        dlclose(g_remix_dl);
#endif
        g_remix_dl = nullptr;
    }
    g_remix_plugin_loaded = false;
    g_remix_plugin_size = 0;
    std::memset(&g_remix_plugin, 0, sizeof(g_remix_plugin));
}

}  // extern "C"
