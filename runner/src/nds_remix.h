// nds_remix.h -- optional Visual Remix presentation adapter.
//
// Compile-time adapter for recomp-remix-api (recomp_remix_api.h). Built only
// when NDS_ENABLE_VISUAL_REMIX is set; a build without it contains none of
// this code.
//
// Presentation only, read-only inputs. The adapter is activated strictly by an
// enabled data-only mod package that names the trusted plugin
// "ndsrecomp.visual_remix". There is no runtime library loading, no
// environment variable, no settings key, no command-line switch and no startup
// probe. With no remix package enabled nothing is logged or allocated and the
// present-time hook is one null check.
//
// The DS shows two pictures. Each LCD is remixed on its own: one remix context
// per screen, both created from the same package. Each context receives the
// finished picture of its screen with the depth and the HUD mask of that same
// picture. No sprite, layer or 3D draw list is submitted; see
// docs/VISUAL_REMIX.md.
#pragma once

#include "remix_layers.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>

namespace nds_remix {

inline constexpr char kPluginId[] = "ndsrecomp.visual_remix";
inline constexpr int kScreens = 2;  // 0 = top LCD, 1 = bottom LCD

// Register the plugin with the mod runtime. Call once, before
// nds_mods_initialize. Registration alone changes nothing. In a network
// session the plugin stays registered, so an enabled package is still
// accepted, but it never activates.
void register_mod_plugin(bool network_session);

// Activate directly from a package root (used by the plugin callback and by
// tests). Fails closed for both screens. Returns the RrmxStatus value; 0 is
// success.
int activate_package(const char* game_id, const char* display_name,
                     const char* package_root, char* error, std::size_t error_cap);

bool active() noexcept;

// One LCD's picture: ARGB8888, row stride = width.
struct Picture {
    const std::uint32_t* pixels = nullptr;
    int width = 0;
    int height = 0;
    // What each of these pixels shows (remix_layers.h), same size and stride.
    // Null for a picture without a 3D scene.
    const std::uint32_t* layers = nullptr;
    DepthScale scale{};
    // Set on a remixed picture: the same number means the same pixels as
    // before, so a presenter that still holds them has nothing to upload.
    std::uint64_t serial = 0;
};

// Process the finished picture of one screen. The input is never modified.
// Returns the remixed picture and its size, or nullptr when inactive or when
// the core produced nothing, so ordinary presentation continues. The pointer
// stays valid until the next call for the same screen or until the remix ends.
// Every returned pixel is opaque.
//
// When the picture, its layers and its depth scale are the ones of the previous
// call for this screen, and nothing in the package can move by itself, the
// previous result is returned and the core is not called. `out_serial` changes
// whenever the core ran.
const std::uint32_t* process(int screen, const Picture& source, int* out_width, int* out_height,
                             std::uint64_t* out_serial = nullptr);

// Process both LCDs for one present. `shown` always ends up holding what to
// present for each screen: the remixed picture, or the source picture itself
// when that screen was not remixed. If the remix is lost while either screen
// is processed, both come back as their source, so the two screens change
// back together.
//
// A picture the GPU is still finishing can come last: `late_screen` is then
// processed after the other one, and `late` is called just before that to fill
// in its picture. If `late` fails, the result is false and nothing is shown.
using LatePicture = std::function<bool(Picture&)>;
bool process_screens(const Picture source[kScreens], Picture shown[kScreens],
                     int late_screen = -1, const LatePicture& late = {});

// Whether a remix.json only uses settings that draw the same picture from the
// same input. Anything that is documented to move, and anything unknown, says no.
bool draws_still(std::string_view remix_json);

// Split a loop over a large picture between a few threads. They exist only
// after the first large picture of an active remix.
void parallel(std::size_t count, const std::function<void(std::size_t begin, std::size_t end)>& body);

// Build version text. With no core linked this returns `base` itself (the
// same pointer, null included) and leaves `out` untouched.
const char* format_build_version(const char* base, char* out, std::size_t cap);

// Destroy the remix contexts first, then release every host buffer.
void shutdown();

}  // namespace nds_remix
