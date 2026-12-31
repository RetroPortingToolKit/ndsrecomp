// SPDX-License-Identifier: GPL-3.0-or-later
// OpenGL side of the Visual Remix hook: draw a finished screen offscreen with
// one layer word per pixel, read both back, and draw a returned picture where
// the screen would have been. Used only while a remix is active. Every call
// needs the presenter's GL context and leaves the GL state as it found it.
#pragma once
#include "../nds_remix.h"
#include <cstdint>
#include <string>
#include <vector>

namespace nds_remix_pass {

// Depth of the last 3D frame: the native GL depth texture, or the result
// buffer of the compute renderer.
struct DepthSource {
    uint32_t texture = 0;
    uint32_t buffer = 0;
};
// Into an R32UI texture of width x height, taking every `every`-th texel of
// every `every`-th row.
bool copy_depth(const DepthSource& source, uint32_t* texture, int width, int height, int every = 1);
// The same into memory.
bool read_depth(const DepthSource& source, int width, int height, int every, std::vector<uint32_t>& out);
bool upload_words(uint32_t* texture, const uint32_t* words, int width, int height);

// The present shader with its layer output switched on.
std::string layer_shader(const char* fragment);

// Bind an offscreen screen of this size: color at output 0, words at output 1.
// `request` starts to copy both to memory and returns at once. `finish` waits
// for them: top row first, as ARGB8888 and as layer words. They stay readable
// until the next `request` for the same LCD.
bool begin_screen(int width, int height);
bool request_screen(int screen);
bool finish_screen(int screen, const uint32_t*& pixels, const uint32_t*& words);

// Pictures standing in for the two screens until they are cleared. One that
// was the last one set for its screen is not uploaded again.
bool set_picture(int screen, const nds_remix::Picture& picture);
bool has_picture(int screen);
void clear_pictures();
struct Placement {
    uint32_t framebuffer = 0;
    int x = 0, y = 0, width = 0, height = 0;
    bool top_row_first = false;       // the target's first row is the top one
    float opacity = 1.0f;
    const uint32_t* black = nullptr;  // overlay drawn over black and over white,
    const uint32_t* white = nullptr;  // overlay_width x 192
    int overlay_width = 0;            // also the screen's LCD columns
    int shown = 0;                    // LCD columns to show, centred; 0 = all
};
bool draw_picture(int screen, const Placement& placement);

void stop();

}  // namespace nds_remix_pass
