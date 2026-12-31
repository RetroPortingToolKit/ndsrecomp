#pragma once
#include <algorithm>
#include <cstdint>

enum class NdsScreenLayout : uint8_t { Stacked, Separate, PictureInPicture };
enum class NdsPipCorner : uint8_t { TopLeft, TopRight, BottomLeft, BottomRight };
enum class NdsPipMainScreen : uint8_t { Top, Bottom };
// Overlay: the inset lies on the main screen and shows its whole LCD, widened
// or not. Beside: the inset keeps the console's 4:3 LCD and moves into the free
// space beside the main screen as far as the window has any.
enum class NdsPipInset : uint8_t { Overlay, Beside };

// Black lines between the stacked screens, for the hinge that artwork is drawn
// across. The console's own distance is about 88: the original DS has 21 mm
// there at 0.24 mm a line. A monitor shows it larger, so the default is less.
inline constexpr int kNdsScreenGapDefault = 32;
inline constexpr int nds_screen_gap_size(int lines) { return std::clamp(lines, 1, 192); }

// Logical coordinates shared by presentation and touchscreen hit testing.
struct NdsScreenRect { int x{}, y{}, w{}, h{}; };
struct NdsScreenPlacement {
    NdsScreenRect screens[2];
    int shown[2]{};  // LCD columns in that rectangle, centred; 0 = all
    int width{}, height{};
    unsigned main_screen{};
    bool pip{};
};

// Presentation-only alpha, rounded to the nearest portable 8-bit value.
// Physical LCD images and the main screen always retain their opaque pixels.
inline constexpr uint8_t kNdsPipOpacity = (255u * 90u + 50u) / 100u;
inline uint8_t nds_screen_opacity(const NdsScreenPlacement& p, unsigned screen) {
    return p.pip && screen != p.main_screen ? kNdsPipOpacity : 255;
}
inline uint32_t nds_screen_blend_pixel(uint32_t background, uint32_t foreground, uint8_t opacity) {
    uint32_t result = 0xFF000000u;
    for (unsigned shift : {0u, 8u, 16u}) {
        const unsigned value = (((foreground >> shift) & 255u) * opacity +
            ((background >> shift) & 255u) * (255u - opacity) + 127u) / 255u;
        result |= value << shift;
    }
    return result;
}

// Logical columns a window has at the height of one LCD.
inline int nds_window_columns(int w, int h) { return w > 0 && h > 0 ? (192 * w + h) / (2 * h) * 2 : 0; }

inline NdsScreenPlacement nds_screen_placement(
    NdsScreenLayout layout, int top_width, int bottom_width,
    NdsPipCorner corner = NdsPipCorner::BottomRight,
    NdsPipMainScreen main = NdsPipMainScreen::Top,
    int gap = 0,       // stacked only: lines between the screens
    NdsPipInset beside = NdsPipInset::Overlay,
    int columns = 0) {  // Beside only: nds_window_columns of the window
    top_width = std::max(top_width, 256);
    bottom_width = std::max(bottom_width, 256);
    NdsScreenPlacement p{};
    p.pip = layout == NdsScreenLayout::PictureInPicture;
    p.main_screen = p.pip && main == NdsPipMainScreen::Bottom ? 1u : 0u;
    if (p.pip) {
        const int widths[2]{top_width, bottom_width};
        const unsigned inset = p.main_screen ^ 1u;
        const int main_width = widths[p.main_screen];
        const int shown = beside == NdsPipInset::Beside ? 256 : widths[inset];
        p.shown[p.main_screen] = main_width; p.shown[inset] = shown;
        p.width = main_width; p.height = 192;
        constexpr int margin = 6;
        const int inset_width = std::min(shown * 72 / 192, main_width - margin*2);
        const int inset_height = std::max(1, inset_width * 192 / shown);
        const bool right = corner == NdsPipCorner::TopRight || corner == NdsPipCorner::BottomRight;
        const bool bottom = corner == NdsPipCorner::BottomLeft || corner == NdsPipCorner::BottomRight;
        int main_x = 0;
        if (beside == NdsPipInset::Beside) {
            // The main screen stays centred when the inset fits next to it, and
            // otherwise gives way to the other side.
            const int room = inset_width + margin*2;
            p.width = std::clamp(columns, main_width, main_width + room*2);
            const int spare = p.width - main_width;
            main_x = std::max(0, std::min(spare/2, spare - room));
            if (!right) main_x = spare - main_x;
        }
        p.screens[p.main_screen] = {main_x, 0, main_width, p.height};
        p.screens[inset] = {right ? p.width - margin - inset_width : margin,
                            bottom ? p.height - margin - inset_height : margin,
                            inset_width, inset_height};
    } else {
        p.width = std::max(top_width, bottom_width);
        p.height = layout == NdsScreenLayout::Separate ? 192 : 384 + gap;
        p.screens[0] = {(p.width-top_width)/2, 0, top_width, 192};
        p.screens[1] = {(p.width-bottom_width)/2,
                        layout == NdsScreenLayout::Separate ? 0 : 192 + gap,
                        bottom_width, 192};
    }
    return p;
}

inline bool nds_screen_rect_contains(const NdsScreenRect& r, float x, float y) {
    return x >= r.x && y >= r.y && x < r.x+r.w && y < r.y+r.h;
}

inline NdsScreenRect nds_bottom_touch_rect(const NdsScreenPlacement& p, int bottom_width) {
    const auto& r = p.screens[1];
    const int native_width = r.w * 256 / std::max(p.shown[1] ? p.shown[1] : bottom_width, 256);
    return {r.x + (r.w-native_width)/2, r.y, native_width, r.h};
}

inline bool nds_screen_touch_position(const NdsScreenPlacement& p, int bottom_width,
                                       float x, float y, float* touch_x, float* touch_y) {
    // A top-screen inset covers the bottom LCD when the generic layout swaps.
    if (p.pip && p.main_screen == 1 && nds_screen_rect_contains(p.screens[0], x, y))
        return false;
    const auto r = nds_bottom_touch_rect(p, bottom_width);
    if (!r.w || !r.h || !nds_screen_rect_contains(r, x, y)) return false;
    if (touch_x) *touch_x = (x-r.x)*256.0f/r.w;
    if (touch_y) *touch_y = (y-r.y)*192.0f/r.h;
    return true;
}
