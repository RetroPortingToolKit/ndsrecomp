#include "display_limits.h"
#include "title_patches.h"

#include <cmath>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "gpu3d.h"
#include "runtime_arm.h"
#include "scheduler.h"
#include "state.h"

namespace {

constexpr uint32_t kMainRamBase = 0x02000000u;
constexpr uint32_t kSm64dsClipper = 0x0209F43Cu;
constexpr uint32_t kPlane0 = kSm64dsClipper + 0x04u;
constexpr uint32_t kPlane2 = kSm64dsClipper + 0x1Cu;
constexpr uint32_t kAspect = kSm64dsClipper + 0x4Cu;
constexpr int32_t kNativeAspect = 0x1555;
constexpr double kFix12One = 4096.0;
constexpr uint32_t kSm64dsSetClipper = 0x020156DCu;
// SetFields stores aspect/FOV/near/far, then tail-calls the game's Rebuild.
// Keep the camera's projection aspect untouched: the renderer widens it.
constexpr uint32_t kSm64dsSetClipperOriginal[8] = {
    0xE580104Cu, 0xE1C025B8u, 0xE59D1000u, 0xE5803050u,
    0xE59FC004u, 0xE5801054u, 0xE12FFF1Cu, 0x0201559Cu,
};
// AMHE0's native touch-look routine consumes these signed, per-frame fields.
// Feeding deltas here while holding the stylus at center preserves the game
// path but removes the finite physical touchscreen edge.
constexpr uint32_t kMphUs10PlayerPosition = 0x020D9CB8u;
constexpr uint32_t kMphUs10ChosenHunter = 0x020CB51Cu;
constexpr uint32_t kMphUs10MorphState = 0x020DA818u;
constexpr uint32_t kMphUs10JumpFlag = 0x020DABD9u;
constexpr uint32_t kMphUs10WeaponChange = 0x020DABDBu;
constexpr uint32_t kMphUs10SelectedWeapon = 0x020DABE3u;
constexpr uint32_t kMphUs10SpecialWeaponSlot = 0x020DA86Eu;
constexpr uint32_t kMphUs10GameMode = 0x020E78FCu;
constexpr uint32_t kMphUs10MapOrUserActionPaused = 0x020FB458u;
constexpr uint32_t kMphUs10AimX = 0x020DE526u;
constexpr uint32_t kMphUs10AimY = 0x020DE52Eu;
constexpr uint32_t kMphUs10MorphStride = 0xF30u;
constexpr uint32_t kMphUs10AimStride = 0x48u;
constexpr uint32_t kMphUs10BoostingOffset = 0x46u;
constexpr uint8_t kMphUs10MaxPlayerPosition = 3u;
constexpr uint32_t kMphOverlay0Identity = 0x02102228u;
constexpr uint32_t kMphOverlay0IdentityValue = 0xE59F106Cu;
constexpr uint32_t kMphFrontendMenuList = 0x0214C7E0u;
constexpr int32_t kMphFrontendMenuListValue = 0x021D8DD4u;
constexpr uint32_t kMphFrontendCurrentMenu = 0x0214C7E4u;
constexpr int32_t kMphBriefingMenuValue = 0x021DB9CCu;

// AMHE0 adventure mode builds every frustum from a 4:3 literal and from two
// aspect numerators baked into Camera_SetupProjection and Rooms_TraverseAndDraw.
// Widening this guarded word group makes the guest itself produce band-wide
// frusta, sub-frusta and portal screen bboxes; the neighbours are residency
// guards, so multiplayer overlays and menus simply fail the match.
constexpr uint32_t kMphWideSiteCount = 5u;
struct MphWideSite {
    uint32_t addr;
    uint32_t native;
    uint32_t neighbor_addr;
    uint32_t neighbor;
};
constexpr MphWideSite kMphWideSites[kMphWideSiteCount] = {
    {0x02110820u, 0x00001555u, 0x0211081Cu, 0x021230CCu},
    {0x0211C620u, 0xE2810001u, 0x0211C618u, 0xE59A1670u},
    {0x02110FF8u, 0xE5990670u, 0x02110FFCu, 0xE5991664u},
    {0x0211C624u, 0xE3A01B02u, 0x0211C62Cu, 0xE2A21000u},
    {0x0211C628u, 0xE0933001u, 0x0211C618u, 0xE59A1670u},
};
constexpr uint32_t kMphWidthShiftAddress = 0x02111000u;
constexpr uint32_t kMphWidthShiftNative = 0xE1A00600u; // mov r0,r0,lsl#12

bool g_sm64ds_adaptive = false;
bool g_sm64ds_title = false;
bool g_sm64ds_setter_active = false;
bool g_sm64ds_setter_recognized = false;
bool g_mkds_adaptive = false;
uint16_t g_mkds_adaptive_width = 0;
bool g_mkds_object_wide_active = false;
uint64_t g_mkds_object_wide_applied = 0;
bool g_mph_mouse_aim = false;
bool g_mph_adaptive = false;
bool g_mph_adaptive_centered_native = false;
bool g_logged_sm64ds_clipper = false;

bool g_mph_adventure_wide = false;
bool g_mph_adventure_title = false;
uint16_t g_mph_adventure_width = 0;
uint32_t g_mph_wide_words[kMphWideSiteCount] = {};
uint32_t g_mph_width_shift = kMphWidthShiftNative;
uint32_t g_mph_jump_restore_addr = 0;
uint8_t g_mph_jump_restore_value = 0;
uint8_t g_mph_jump_restore_player_position = 0;
uint8_t g_mph_jump_restore_frames = 0;
bool g_mph_wide_active = false;
bool g_logged_mph_wide_active = false;
bool g_logged_mph_wide_lost = false;
bool g_logged_mph_wide_width = false;
uint64_t g_mph_wide_applied[kMphWideSiteCount] = {};
uint64_t g_mph_wide_frames_active = 0;
uint64_t g_mph_wide_frames_inactive = 0;

bool read_main_ram32(uint32_t addr, int32_t* out) {
    if (!out || addr < kMainRamBase) return false;
    BusRegion main_ram{};
    if (!bus_get_region("mainram", &main_ram)) return false;
    const uint32_t offset = addr - kMainRamBase;
    if (offset > main_ram.len || main_ram.len - offset < sizeof(*out))
        return false;
    std::memcpy(out, main_ram.ptr + offset, sizeof(*out));
    return true;
}

bool read_main_ram_word(uint32_t addr, uint32_t* out) {
    int32_t value = 0;
    if (!out || !read_main_ram32(addr, &value)) return false;
    *out = static_cast<uint32_t>(value);
    return true;
}

bool read_main_ram8(uint32_t addr, uint8_t* out) {
    if (!out || addr < kMainRamBase) return false;
    BusRegion main_ram{};
    if (!bus_get_region("mainram", &main_ram)) return false;
    const uint32_t offset = addr - kMainRamBase;
    if (offset >= main_ram.len) return false;
    *out = main_ram.ptr[offset];
    return true;
}

bool mph_local_player_position(uint8_t* out) {
    uint8_t player_position = 0;
    if (!read_main_ram8(kMphUs10PlayerPosition, &player_position) ||
        player_position > kMphUs10MaxPlayerPosition) {
        return false;
    }
    if (out) *out = player_position;
    return true;
}

void cancel_mph_jump_restore() {
    g_mph_jump_restore_addr = 0;
    g_mph_jump_restore_value = 0;
    g_mph_jump_restore_player_position = 0;
    g_mph_jump_restore_frames = 0;
}

uint16_t clamp_signed16_bits(int32_t value) {
    return static_cast<uint16_t>(
        std::clamp(value, static_cast<int32_t>(INT16_MIN),
                   static_cast<int32_t>(INT16_MAX)));
}

// ARM data-processing immediates are an 8-bit value rotated right by an even
// amount. A following fixed-point shift can absorb a factor of two when an
// exact even screen width is not representable by one MOV.
bool encode_arm_mov_r0_imm(uint32_t value, uint32_t* out) {
    for (uint32_t rot = 0; rot < 16u; ++rot) {
        const uint32_t shift = rot * 2u;
        const uint32_t imm8 = shift == 0u
            ? value
            : ((value << shift) | (value >> (32u - shift)));
        if (imm8 <= 0xFFu) {
            *out = 0xE3A00000u | (rot << 8) | imm8;
            return true;
        }
    }
    return false;
}

bool materialize_mph_width(uint32_t width, uint32_t* words, uint32_t* shift) {
    if (width < 256u || width > kNdsMaxAdaptiveWidth) return false;
    uint32_t mov = 0;
    bool half_width = false;
    if (!encode_arm_mov_r0_imm(width, &mov)) {
        if ((width & 1u) != 0u || !encode_arm_mov_r0_imm(width / 2u, &mov))
            return false;
        half_width = true;
    }
    words[0] = (kNativeAspect * width + 128u) / 256u;
    words[1] = 0xE2810000u | (std::min)(width - 255u, 255u);
    words[2] = mov;
    words[3] = kMphWideSites[3].native;
    words[4] = kMphWideSites[4].native;
    if (width > 510u) {
        // The original sequence adds one to the viewport span, loads 2048
        // into r1, adds it to r3 with flags, then overwrites r1 with ADC.
        // Split the wider span across two immediate ADDs and fold the 2048
        // into ADDS. Live registers and the carry into ADC are unchanged.
        words[3] = 0xE2800000u | (width - 510u); // add r0,r0,#remaining
        words[4] = 0xE2933B02u;                // adds r3,r3,#2048
    }
    // Rooms_TraverseAndDraw shifts this numerator after its unchanged r1
    // load. MOV 171 + LSL 13 produces 342<<12 on the original ARM ISA.
    *shift = half_width ? 0xE1A00680u : kMphWidthShiftNative;
    return true;
}

void patch_mph_adventure_wide() {
    // The wide words bake the adaptive width into guest constants, so they
    // are only correct when the 3D engine actually renders at that width.
    // A disabled/native-width profile can also restore a wide current-build
    // state. Restore only a complete recognized group before guest execution.
    const bool wide = g_mph_adventure_wide &&
        nds_gpu3d_output_width() == g_mph_adventure_width;
    if (g_mph_adventure_wide && !wide) {
        if (!g_logged_mph_wide_width) {
            std::fprintf(stderr,
                         "[mph] adventure wide frustum idle (render width %u, "
                         "configured %u)\n",
                         static_cast<unsigned>(nds_gpu3d_output_width()),
                         static_cast<unsigned>(g_mph_adventure_width));
            g_logged_mph_wide_width = true;
        }
    }

    // Preflight the complete group before changing code. In particular, a
    // half-width MOV and its adjusted fixed-point shift must be installed
    // together. A current-build state can restore any earlier valid width
    // while the host keeps its new width, so recognize complete groups.
    bool active = true;
    uint32_t words[kMphWideSiteCount] = {};
    for (uint32_t i = 0; i < kMphWideSiteCount; ++i) {
        const MphWideSite& site = kMphWideSites[i];
        uint32_t neighbor = 0;
        if (!read_main_ram_word(site.addr, &words[i]) ||
            !read_main_ram_word(site.neighbor_addr, &neighbor)) {
            active = false;
            continue;
        }
        active &= neighbor == site.neighbor;
    }
    uint32_t shift = 0;
    active &= read_main_ram_word(kMphWidthShiftAddress, &shift);
    bool native_group = shift == kMphWidthShiftNative;
    for (uint32_t i = 0; i < kMphWideSiteCount; ++i)
        native_group &= words[i] == kMphWideSites[i].native;
    bool known_group = g_mph_adventure_wide && shift == g_mph_width_shift &&
        std::equal(words, words + kMphWideSiteCount, g_mph_wide_words);
    if (!known_group && (words[1] & 0xFFFFFF00u) == 0xE2810000u) {
        uint32_t expected[kMphWideSiteCount] = {}, expected_shift = 0;
        const uint32_t restored_width = words[1] == 0xE28100FFu &&
            (words[3] & 0xFFFFFF00u) == 0xE2800000u && words[4] == 0xE2933B02u
                ? 510u + (words[3] & 0xFFu) : (words[1] & 0xFFu) + 255u;
        known_group = materialize_mph_width(restored_width, expected, &expected_shift) &&
            shift == expected_shift &&
            std::equal(words, words + kMphWideSiteCount, expected);
    }
    active &= native_group || known_group;
    uint32_t target[kMphWideSiteCount] = {};
    for (uint32_t i = 0; i < kMphWideSiteCount; ++i)
        target[i] = wide ? g_mph_wide_words[i] : kMphWideSites[i].native;
    const uint32_t target_shift = wide ? g_mph_width_shift : kMphWidthShiftNative;
    if (active) {
        for (uint32_t i = 0; i < kMphWideSiteCount; ++i) {
            if (words[i] != target[i])
                bus_write_u32_slow(kMphWideSites[i].addr, target[i]);
            if (words[i] != target[i] ||
                (i == 2u && shift != target_shift)) ++g_mph_wide_applied[i];
            uint32_t actual = 0;
            active &= read_main_ram_word(kMphWideSites[i].addr, &actual) &&
                actual == target[i];
        }
        if (shift != target_shift)
            bus_write_u32_slow(kMphWidthShiftAddress, target_shift);
        uint32_t actual = 0;
        active &= read_main_ram_word(kMphWidthShiftAddress, &actual) &&
            actual == target_shift;
    }
    active &= wide;

    if (active) ++g_mph_wide_frames_active;
    else ++g_mph_wide_frames_inactive;

    if (active && !g_logged_mph_wide_active) {
        std::fprintf(stderr,
                     "[mph] adventure wide frustum enabled (%u px)\n",
                     static_cast<unsigned>(g_mph_adventure_width));
        g_logged_mph_wide_active = true;
    } else if (wide && !active && g_logged_mph_wide_active &&
               !g_logged_mph_wide_lost) {
        std::fprintf(stderr,
                     "[mph] adventure wide frustum inactive "
                     "(overlay not resident)\n");
        g_logged_mph_wide_lost = true;
    }

    g_mph_wide_active = active;
    nds_gpu3d_set_guest_wide_projection(active);
}

uint32_t sm64ds_clipper_aspect() {
    const uint16_t width = g_sm64ds_adaptive
        ? std::clamp<uint16_t>(nds_gpu3d_output_width(), 256u, kNdsMaxAdaptiveWidth)
        : 256u;
    return (uint32_t(kNativeAspect) * width + 128u) / 256u;
}

void patch_sm64ds_clipper() {
    if (!g_sm64ds_title) return;
    const auto& arm9 = g_nds_active == NDS_ARM9 ? g_cpu : scheduler_cpu_state(NDS_ARM9);
    // An exception handler may have suspended a partially executed setter.
    // It has no ordinary nested calls before its final tail transfer.
    const uint32_t mode = arm9.cpsr & 0x1Fu;
    if (mode != 0x10u && mode != 0x1Fu) return;
    if (arm9.R[15] >= kSm64dsSetClipper && arm9.R[15] < kSm64dsSetClipper + 28u)
        return;
    uint32_t current[8]{};
    uint32_t replacement[8];
    std::copy(std::begin(kSm64dsSetClipperOriginal), std::end(kSm64dsSetClipperOriginal), replacement);
    const uint32_t aspect = sm64ds_clipper_aspect();
    if (g_sm64ds_adaptive) {
        replacement[0] = 0xE59FC014u; // ldr ip,[pc,#20]: our aspect literal
        replacement[4] = 0xE580C04Cu; // str ip,[r0,#0x4c], before Rebuild
        replacement[6] = 0xEAFFFFA8u; // b 0x0201559c; no IP target needed
        replacement[7] = aspect;
    }
    bool original = true, ours = true;
    for (unsigned i = 0; i < 8u; ++i) {
        if (!read_main_ram_word(kSm64dsSetClipper + i * 4u, &current[i])) return;
        original &= current[i] == kSm64dsSetClipperOriginal[i];
        const uint32_t patched = i == 0u ? 0xE59FC014u : i == 4u ? 0xE580C04Cu :
            i == 6u ? 0xEAFFFFA8u : kSm64dsSetClipperOriginal[i];
        ours &= i == 7u
            ? current[i] >= uint32_t(kNativeAspect) &&
                current[i] <= (uint32_t(kNativeAspect) * kNdsMaxAdaptiveWidth + 128u) / 256u
            : current[i] == patched;
    }
    g_sm64ds_setter_active = false;
    g_sm64ds_setter_recognized = original || ours;
    if (!original && !ours) return; // another mod owns this body
    for (unsigned i = 0; i < 8u; ++i)
        if (current[i] != replacement[i])
            bus_write_u32_slow(kSm64dsSetClipper + i * 4u, replacement[i]);
    g_sm64ds_setter_active = g_sm64ds_adaptive;
    if (g_sm64ds_setter_active && !g_logged_sm64ds_clipper) {
        std::fprintf(stderr, "[sm64ds] guarded actor/tree frustum setter enabled (aspect %u)\n", aspect);
        g_logged_sm64ds_clipper = true;
    }
}

void resize_sm64ds_clipper() {
    if (!g_sm64ds_title || !g_sm64ds_setter_recognized) return;
    // Projection-mode writes occur outside the plane builder. Reconcile the
    // completed frustum after a host-width change (or a restored old state),
    // never halfway through the game's four-plane normalization.
    int32_t aspect = 0;
    const uint32_t desired = sm64ds_clipper_aspect();
    if (!read_main_ram32(kAspect, &aspect) || aspect < kNativeAspect ||
        uint32_t(aspect) > (uint32_t(kNativeAspect) * kNdsMaxAdaptiveWidth + 128u) / 256u ||
        uint32_t(aspect) == desired)
        return;
    if (g_sm64ds_adaptive && !g_sm64ds_setter_active) return;
    const double scale = static_cast<double>(desired) / aspect;
    uint32_t vtable = 0;
    if (!read_main_ram_word(kSm64dsClipper, &vtable) || vtable != 0x0208E730u) return;
    const uint32_t addresses[2] = {kPlane0, kPlane2};
    int32_t planes[2][2]{};
    for (unsigned i = 0; i < 2u; ++i) {
        int32_t x = 0, y = 0, z = 0;
        if (!read_main_ram32(addresses[i], &x) ||
            !read_main_ram32(addresses[i] + 4u, &y) ||
            !read_main_ram32(addresses[i] + 8u, &z) ||
            y != 0 || x == 0 || x < -4096 || x > 4096 || z <= 0 || z > 4096)
            return;
        const double wide_z = z * scale;
        const double length = std::hypot(static_cast<double>(x), wide_z);
        planes[i][0] = static_cast<int32_t>(std::lround(x * kFix12One / length));
        planes[i][1] = static_cast<int32_t>(std::lround(wide_z * kFix12One / length));
    }
    for (unsigned i = 0; i < 2u; ++i) {
        bus_write_u32_slow(addresses[i], static_cast<uint32_t>(planes[i][0]));
        bus_write_u32_slow(addresses[i] + 8u, static_cast<uint32_t>(planes[i][1]));
    }
    bus_write_u32_slow(kAspect, desired);
}

void patch_mkds_object_clipper() {
    g_mkds_object_wide_active = false;
    const uint16_t width = nds_gpu3d_output_width();
    if (!g_mkds_adaptive || width <= 256u || width > g_mkds_adaptive_width)
        return;

    // AMCE0 cam_updateFrustum builds object planes at 020D4A20, then
    // selects GX projection mode at 02077238. mobj's 020D4F94 subsequently
    // rotates these planes into world space. The camera/projection itself
    // stays native: the renderer already widens it, so changing it here
    // would widen the view twice. race_getCamera (02061808) reads 0217AA4C:
    // use that active render camera, not the player camera at 0217AC74, which
    // differs during intro/replay/AI camera rendering. Guard code and camera.
    uint32_t call = 0, transform = 0, camera = 0;
    if (!read_main_ram_word(0x0207722Cu, &call) || call != 0xFA0175FBu ||
        !read_main_ram_word(0x020D5094u, &transform) ||
        transform != 0x0217B550u ||
        !read_main_ram_word(0x0217AA4Cu, &camera) ||
        camera < kMainRamBase || camera > 0x023FFD90u || (camera & 3u))
        return;
    int32_t aspect = 0, near = 0, left = 0, right = 0;
    if (!read_main_ram32(camera + 0x6Cu, &aspect) || aspect != kNativeAspect ||
        !read_main_ram32(camera + 0x70u, &near) || near <= 0 || near > 0x100000 ||
        !read_main_ram32(camera + 0x80u, &left) || left == 0 ||
        left < -0x100000 || left > 0x100000 ||
        !read_main_ram32(camera + 0x84u, &right) || right != -left)
        return;

    const double extent = std::abs(static_cast<double>(left));
    const double native_length = std::hypot(static_cast<double>(near), extent);
    const double wide_extent = extent * width / 256.0;
    const double wide_length = std::hypot(static_cast<double>(near), wide_extent);
    const int32_t native_x = static_cast<int32_t>(std::lround(near * kFix12One / native_length));
    const int32_t native_z = static_cast<int32_t>(std::lround(extent * kFix12One / native_length));
    const int32_t wide_x = static_cast<int32_t>(std::lround(near * kFix12One / wide_length));
    const int32_t wide_z = static_cast<int32_t>(std::lround(wide_extent * kFix12One / wide_length));
    int32_t planes[2][3]{};
    bool replace[2]{};
    for (unsigned i = 0; i < 2u; ++i) {
        for (unsigned axis = 0; axis < 3u; ++axis)
            if (!read_main_ram32(0x0217B550u + i * 12u + axis * 4u,
                                 &planes[i][axis])) return;
        const int32_t x = planes[i][0], z = planes[i][2];
        if (planes[i][1] != 0 || x < -4096 || x > 4096 || x == 0 ||
            z <= 0 || z > 4096) return;
        // The SDK's integer vector normalization differs by a few Fix12
        // units from rounded host math. Recognize either native or already
        // widened planes, including after a savestate load; never rescale
        // the previously widened result or accept another camera's planes.
        const auto matches = [&](int32_t expected_x, int32_t expected_z) {
            return std::abs(std::abs(x) - expected_x) <= 4 &&
                   std::abs(z - expected_z) <= 4;
        };
        if (matches(wide_x, wide_z)) continue;
        if (!matches(native_x, native_z)) return;
        replace[i] = true;
    }
    if ((planes[0][0] < 0) == (planes[1][0] < 0)) return;
    for (unsigned i = 0; i < 2u; ++i) {
        if (!replace[i]) continue;
        const uint32_t address = 0x0217B550u + i * 12u;
        bus_write_u32_slow(address, static_cast<uint32_t>(
            planes[i][0] < 0 ? -wide_x : wide_x));
        bus_write_u32_slow(address + 8u, static_cast<uint32_t>(wide_z));
        ++g_mkds_object_wide_applied;
    }
    g_mkds_object_wide_active = true;
}

bool mph_briefing_active() {
    int32_t overlay_identity = 0;
    int32_t menu_list = 0;
    int32_t current_menu = 0;
    return read_main_ram32(kMphOverlay0Identity, &overlay_identity) &&
           read_main_ram32(kMphFrontendMenuList, &menu_list) &&
           read_main_ram32(kMphFrontendCurrentMenu, &current_menu) &&
           static_cast<uint32_t>(overlay_identity) == kMphOverlay0IdentityValue &&
           menu_list == kMphFrontendMenuListValue &&
           current_menu == kMphBriefingMenuValue;
}

}  // namespace

void nds_title_patches_set_sm64ds_adaptive(bool enabled, bool matching_title) {
    g_sm64ds_title = matching_title;
    g_sm64ds_adaptive = enabled && matching_title;
    g_sm64ds_setter_active = false;
    g_sm64ds_setter_recognized = false;
}

void nds_title_patches_set_mkds_adaptive(bool enabled, uint16_t adaptive_width) {
    g_mkds_adaptive = enabled && adaptive_width > 256u && adaptive_width <= kNdsMaxAdaptiveWidth;
    g_mkds_adaptive_width = adaptive_width;
    g_mkds_object_wide_active = false;
    g_mkds_object_wide_applied = 0;
}

void nds_title_patches_projection_begin() {
    if (g_sm64ds_title) {
        patch_sm64ds_clipper();
        resize_sm64ds_clipper();
    }
    if (g_mkds_adaptive) patch_mkds_object_clipper();
}

void nds_title_patches_set_mph_mouse_aim(bool enabled) {
    g_mph_mouse_aim = enabled;
    if (!enabled) cancel_mph_jump_restore();
}

void nds_title_patches_set_mph_adventure_wide(bool enabled,
                                              uint16_t adaptive_width,
                                              bool matching_title) {
    g_mph_adventure_title = matching_title;
    g_mph_adventure_wide = false;
    g_mph_adventure_width = 0;
    if (enabled && matching_title) {
        if (adaptive_width < 256u || adaptive_width > kNdsMaxAdaptiveWidth) {
            std::fprintf(stderr,
                "[mph] adaptive width %u is out of range for the adventure "
                "wide frustum; leaving it disabled\n",
                static_cast<unsigned>(adaptive_width));
        } else if (!materialize_mph_width(adaptive_width, g_mph_wide_words,
                                          &g_mph_width_shift)) {
            std::fprintf(stderr,
                "[mph] adaptive width %u is not an ARM immediate; leaving the "
                "adventure wide frustum disabled\n",
                static_cast<unsigned>(adaptive_width));
        } else {
            g_mph_adventure_wide = true;
            g_mph_adventure_width = adaptive_width;
        }
    }
    if (!g_mph_adventure_wide) {
        g_mph_wide_active = false;
        nds_gpu3d_set_guest_wide_projection(false);
    }
}

void nds_title_patches_set_mph_adaptive(bool enabled) {
    g_mph_adaptive = enabled;
    if (!enabled) g_mph_adaptive_centered_native = false;
}

bool nds_title_patches_apply_mph_mouse_delta(int32_t dx, int32_t dy) {
    if (!g_mph_mouse_aim || (dx == 0 && dy == 0)) return false;
    uint8_t player_position = 0;
    if (!mph_local_player_position(&player_position)) {
        return false;
    }
    const uint32_t player_aim_offset =
        static_cast<uint32_t>(player_position) * kMphUs10AimStride;
    if (dx != 0)
        bus_write_u16_slow(kMphUs10AimX + player_aim_offset,
                           clamp_signed16_bits(dx));
    if (dy != 0)
        bus_write_u16_slow(kMphUs10AimY + player_aim_offset,
                           clamp_signed16_bits(dy));
    return true;
}

bool nds_title_patches_mph_local_morph_ball() {
    if (!g_mph_mouse_aim) return false;
    uint8_t player_position = 0;
    if (!mph_local_player_position(&player_position)) {
        return false;
    }
    uint8_t morph_state = 0;
    return read_main_ram8(
               kMphUs10MorphState +
                   static_cast<uint32_t>(player_position) * kMphUs10MorphStride,
               &morph_state) &&
           morph_state == 0x02u;
}

bool nds_title_patches_mph_should_release_touch_for_morph_boost(bool boost_held) {
    if (!boost_held || !g_mph_mouse_aim) return false;
    uint8_t player_position = 0;
    if (!mph_local_player_position(&player_position)) return false;

    uint8_t chosen_hunter = 0;
    if (!read_main_ram8(kMphUs10ChosenHunter + player_position,
                        &chosen_hunter) ||
        chosen_hunter != 0x00u) {
        return false;
    }

    const uint32_t player_offset =
        static_cast<uint32_t>(player_position) * kMphUs10MorphStride;
    uint8_t morph_state = 0;
    uint8_t is_boosting = 0;
    if (!read_main_ram8(kMphUs10MorphState + player_offset, &morph_state) ||
        morph_state != 0x02u ||
        !read_main_ram8(kMphUs10MorphState + player_offset +
                            kMphUs10BoostingOffset,
                        &is_boosting)) {
        return false;
    }

    // Samus boost charging is the one upstream path that intentionally keeps
    // the stylus released. melonPrimeDS treats any nonzero byte at this field
    // as active boosting, then touches center again so mouse aim keeps working.
    return is_boosting == 0;
}

bool nds_title_patches_request_mph_weapon(uint8_t weapon_index) {
    if (!g_mph_mouse_aim || weapon_index > 8u) return false;
    uint8_t player_position = 0;
    if (!mph_local_player_position(&player_position)) return false;
    uint8_t game_mode = 0;
    uint8_t map_paused = 0;
    if (read_main_ram8(kMphUs10GameMode, &game_mode) && game_mode == 0x02u &&
        read_main_ram8(kMphUs10MapOrUserActionPaused, &map_paused) &&
        map_paused == 0x01u) {
        return false;
    }

    const uint32_t player_offset =
        static_cast<uint32_t>(player_position) * kMphUs10MorphStride;
    // AMHE0's campaign weapon menu locks the special slot while it holds
    // Omega (native guard at 0x02026F58). Requesting a hunter weapon bypasses
    // that menu and the native swap at 0x0200C81C removes Omega ownership.
    // Treat special-weapon shortcuts as this locked slot, including when
    // returning from Power Beam or missiles. Multiplayer keeps native swaps.
    uint8_t special_weapon = 0;
    if (game_mode == 0x02u && weapon_index != 0u && weapon_index != 2u &&
        read_main_ram8(kMphUs10SpecialWeaponSlot + player_offset,
                       &special_weapon) && special_weapon == 8u) {
        weapon_index = 8u;
    }
    const uint32_t selected_weapon_addr =
        kMphUs10SelectedWeapon + player_offset;
    const uint32_t weapon_change_addr = kMphUs10WeaponChange + player_offset;
    const uint32_t jump_flag_addr = kMphUs10JumpFlag + player_offset;
    uint8_t selected_weapon = 0;
    uint8_t weapon_change = 0;
    uint8_t jump_flag = 0;
    if (!read_main_ram8(selected_weapon_addr, &selected_weapon) ||
        !read_main_ram8(weapon_change_addr, &weapon_change) ||
        !read_main_ram8(jump_flag_addr, &jump_flag)) {
        return false;
    }
    if (selected_weapon == weapon_index) return false;

    const bool is_transforming = (jump_flag & 0x10u) != 0;
    const uint8_t original_jump_low = jump_flag & 0x0Fu;
    const bool needs_jump_restore =
        !is_transforming && original_jump_low == 0 &&
        !nds_title_patches_mph_local_morph_ball();
    if (needs_jump_restore) {
        bus_write_u8_slow(jump_flag_addr,
                          static_cast<uint8_t>((jump_flag & 0xF0u) | 0x01u));
        g_mph_jump_restore_addr = jump_flag_addr;
        g_mph_jump_restore_value = original_jump_low;
        g_mph_jump_restore_player_position = player_position;
        g_mph_jump_restore_frames = 4;
    }

    bus_write_u8_slow(weapon_change_addr,
                      static_cast<uint8_t>((weapon_change & 0xF0u) | 0x0Bu));
    bus_write_u8_slow(selected_weapon_addr, weapon_index);
    return true;
}

bool nds_title_patches_mph_adaptive_centered_native() {
    return g_mph_adaptive_centered_native;
}

static_assert(kMphWideSiteCount ==
              sizeof(NdsTitlePatchDebugState::mph_adventure_wide_site_applied) /
                  sizeof(uint64_t));

NdsTitlePatchDebugState nds_title_patches_debug_state() {
    NdsTitlePatchDebugState state{};
    state.mkds_object_wide_enabled = g_mkds_adaptive;
    state.mkds_object_wide_active = g_mkds_object_wide_active;
    state.mkds_object_wide_applied = g_mkds_object_wide_applied;
    state.mph_adventure_wide_enabled = g_mph_adventure_wide;
    state.mph_adventure_wide_active = g_mph_wide_active;
    state.mph_adventure_wide_width = g_mph_adventure_width;
    for (uint32_t i = 0; i < kMphWideSiteCount; ++i)
        state.mph_adventure_wide_site_applied[i] = g_mph_wide_applied[i];
    state.mph_adventure_wide_frames_active = g_mph_wide_frames_active;
    state.mph_adventure_wide_frames_inactive = g_mph_wide_frames_inactive;
    return state;
}

void nds_title_patches_start_frame() {
    // The frontend presents the completed framebuffer after this boundary.
    // Keep this title-specific scene decision on the same frame boundary.
    g_mph_adaptive_centered_native =
        g_mph_adaptive && mph_briefing_active();
    if (!g_mph_mouse_aim) cancel_mph_jump_restore();
    if (g_mph_jump_restore_frames != 0) {
        uint8_t player_position = 0;
        uint8_t jump_flag = 0;
        const uint32_t expected_addr =
            kMphUs10JumpFlag +
            static_cast<uint32_t>(g_mph_jump_restore_player_position) *
                kMphUs10MorphStride;
        if (!mph_local_player_position(&player_position) ||
            player_position != g_mph_jump_restore_player_position ||
            g_mph_jump_restore_addr != expected_addr ||
            !read_main_ram8(g_mph_jump_restore_addr, &jump_flag) ||
            (jump_flag & 0x10u) != 0 || (jump_flag & 0x0Fu) != 0x01u) {
            cancel_mph_jump_restore();
        } else {
            --g_mph_jump_restore_frames;
            if (g_mph_jump_restore_frames == 0) {
                bus_write_u8_slow(
                    g_mph_jump_restore_addr,
                    static_cast<uint8_t>((jump_flag & 0xF0u) |
                                         (g_mph_jump_restore_value & 0x0Fu)));
                cancel_mph_jump_restore();
            }
        }
    }
    if (g_sm64ds_title) patch_sm64ds_clipper();
    if (g_mph_adventure_title) patch_mph_adventure_wide();
}
