// Shared DS application; title identity/capabilities come from title data.
#include "nds_title_data.h"
#include "recomp_launcher.h"
#include "launcher_profile.h"
#include "nds_input_bindings.h"
#include "nds_screen_layout_settings.h"
#include "sha1.h"
#include "launcher_files.h"
#include "recomp_mod.h"
#include <SDL3/SDL.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#include <array>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>
#include <map>

#ifndef NDS_RUNNER_FILENAME
#ifdef _WIN32
#define NDS_RUNNER_FILENAME "nds_runner.exe"
#else
#define NDS_RUNNER_FILENAME "nds_runner"
#endif
#endif

namespace {
constexpr NdsLauncherPipCapabilities kPipCapabilities{NDS_TITLE_PIP_SWAP};
// Present bottom-left first while retaining the stable persisted corner indices.
constexpr const char* kTitleScreenLayoutLabels[] = {
    "Stacked window", "Separate windows",
    NDS_TITLE_PIP_LEFT_FIRST ? "Picture in picture: bottom left" : "Picture in picture: bottom right",
    NDS_TITLE_PIP_LEFT_FIRST ? "Picture in picture: bottom right" : "Picture in picture: bottom left",
    "Picture in picture: top right", "Picture in picture: top left",
};
constexpr int title_layout_index(int layout) {
    // This swap is its own inverse between UI order and stored/shared order.
    return NDS_TITLE_PIP_LEFT_FIRST ? (layout == 2 ? 3 : layout == 3 ? 2 : layout) : layout;
}
const char* title_pip_corner_arg(int layout) {
    return nds_launcher_pip_corner_arg(title_layout_index(layout));
}


constexpr bool kNativePerformance = NDS_TITLE_NATIVE_HOST;
// Connectivity does not change the engine: an enhanced build plays online on
// the same native profile. The runner itself keeps the original ARM7 wireless
// driver whenever --network/--wfc is on (framework nds_service_profile_select).
const char* runner_execution_model_arg() {
    return "default";
}

constexpr bool kNativeGlPreview = NDS_TITLE_NATIVE_GL;

struct ModState {
    rmod_context* catalog = nullptr;
    std::string catalog_image_sha256 = NDS_TITLE_ROM_SHA256;
    bool adaptive_widescreen = NDS_TITLE_WIDESCREEN;
    std::string widescreen_mode = NDS_TITLE_WIDESCREEN_MODE;
    // Owner-selected HD default. internal_resolution
    // multiplies 3D sample density; texture_upscale filters each decoded DS
    // texture once on a cache miss. Both are inert when hd_rendering is off.
    bool hd_rendering = NDS_TITLE_HD_RENDERING;
    int internal_resolution = NDS_TITLE_INTERNAL_RESOLUTION;
    int texture_upscale = NDS_TITLE_TEXTURE_UPSCALE;
    int hd_antialiasing = NDS_TITLE_ANTIALIASING;
    // Frame interpolation. Off by default: it is experimental, presentation
    // only, and it can ghost fast motion, so the untouched 60 Hz frame train
    // stays the reference. The runner makes it inert on its own on <100 Hz
    // displays and on the direct OpenGL compute presenter.
    bool single_screen = false;
    bool frame_interpolation = false;
    int window_scale = 3;
    NdsButtonBindings keyboard_bindings = kNdsDefaultKeys;
    NdsButtonBindings gamepad_bindings = kNdsDefaultPad;
    int display_layout = NDS_TITLE_SCREEN_LAYOUT;
    int fullscreen = 0;
    bool linear_filter = false;
    std::string screen_gap, screen_gap_size;  // the runner's own settings, kept as they are
    int supersampling = 1;
    int antialiasing = 0;
    int volume = 100;
    int player_src = 2;
    std::string player_gamepad_guid;
    bool mouse_aim = true;
    int mouse_sensitivity = 13;
    bool mouse_invert_y = false;
    bool cross_window_mouse_capture = false;
    bool prime_controls = NDS_TITLE_PRIME_CONTROLS;
    bool diagnostics = true;
    bool online_play = NDS_TITLE_ONLINE && NDS_TITLE_ONLINE_DEFAULT;
    std::string renderer_type = NDS_TITLE_RENDERER;
    int virtual_stylus_sensitivity = 20;
    int virtual_stylus = 0;
    std::array<int,2> virtual_stylus_keys{SDL_SCANCODE_TAB,0};
    std::array<int,2> virtual_stylus_pad{
        RECOMP_LAUNCHER_PAD_AXIS(4,1),RECOMP_LAUNCHER_PAD_BUTTON(0)};
    int pad_aim_sensitivity = 100;
    ModState();
    std::map<std::string, std::string> action_bindings;
    // Persisted ROM choice (beads-lqa.3). The shared launcher writes its own
    // rom.cfg sidecars but never reads them back (beads-0fu.1), so the ROM the
    // user picked was lost on every relaunch and the hardcoded bundled default
    // was re-offered -- "ROM not found" for anyone whose dump lives elsewhere.
    // Owning the path here keeps the fix independent of the recomp-ui build.
    std::string rom_path;
    // Persisted BIOS choice, psxrecomp-style: any one of the three retail
    // dump files (its folder is used at launch). Empty = the built-in
    // FreeBIOS + generated firmware.
    std::string bios_path;
    std::string bios7_path;
    std::string bios9_path;
    // beads-yjp.16 -- host-owned online identity. player_name is the DS
    // firmware console nickname the runner writes into its in-memory
    // firmware image (--player-name); it is what a game surfaces as the
    // player's default name and what WFC/Wiimmfi shows to peers. Edited on
    // the dashboard ONLINE card (GameInfo.has_player_name). Defaults to the
    // project identity (owner directive) on both boot paths; clearing the
    // field keeps the firmware's own name (a retail dump's real console
    // nickname, or the generated image's built-in default).
    std::string player_name = "ndsrecomp";
    // Where the runner will look for dumps and for generated-identity.bin
    // when bios_path is empty (the release's own bios folder). Captured once
    // at startup so the identity row can show the MAC without re-deriving
    // the launch-time path.
    std::filesystem::path default_bios_dir;
    std::filesystem::path settings_path;
    std::string last_error;
};

bool ensure_firmware_catalog(ModState& state, const char* image);

std::string stylus_key_name(int code) {
    if (code <= 0 || code >= SDL_SCANCODE_COUNT) return "None";
    const char* name=SDL_GetScancodeName(static_cast<SDL_Scancode>(code));
    return name&&*name?name:"None";
}
const char* stylus_pad_name(int binding) {
    // Shared launcher encodings use SDL's standard button/axis indices.
    static constexpr const char* buttons[]={"Pad A","Pad B","Pad X","Pad Y",
        "Pad Back","None","Pad Start","Pad L3","Pad R3","Pad LB","Pad RB",
        "Pad Up","Pad Down","Pad Left","Pad Right"};
    if(RECOMP_LAUNCHER_PAD_IS_BUTTON(binding)) {
        const int index=RECOMP_LAUNCHER_PAD_BUTTON_CODE(binding);
        if(index>=0&&index<static_cast<int>(std::size(buttons)))return buttons[index];
    }
    if(RECOMP_LAUNCHER_PAD_IS_AXIS(binding)&&RECOMP_LAUNCHER_PAD_AXIS_POSITIVE(binding)) {
        const int axis=RECOMP_LAUNCHER_PAD_AXIS_CODE(binding);
        if(axis==4)return "Pad LT";
        if(axis==5)return "Pad RT";
    }
    return "None";
}
std::vector<std::pair<std::string,std::string>> stylus_launch_args(const ModState& mods) {
    return {{"--virtual-stylus",mods.virtual_stylus<0?"off":"on"},
        {"--virtual-stylus-bind",stylus_key_name(mods.virtual_stylus_keys[0])},
        {"--virtual-stylus-tap-bind",stylus_key_name(mods.virtual_stylus_keys[1])},
        {"--virtual-stylus-pad-hold-bind",stylus_pad_name(mods.virtual_stylus_pad[0])},
        {"--virtual-stylus-pad-tap-bind",stylus_pad_name(mods.virtual_stylus_pad[1])}};
}

// Each launcher starts exactly the engine it was built for, online or not.
const char* runner_filename_arg() {
    return NDS_RUNNER_FILENAME;
}

// Titles with always-on WFC keep that policy (beads-lqa.66). Title data may
// also declare an existing connectivity choice. Neither selects another CPU
// engine or a reference executable.
struct RunnerLaunchProfile {
    const char* runner;
    const char* execution_model;
    bool native_host_profile;
    const char* network;
    const char* wfc;
    const char* wfc_provider;
};
RunnerLaunchProfile runner_launch_profile(const ModState& mods) {
    const char* review=std::getenv("NDS_OWNER_REVIEW");
    const char* offline=std::getenv("NDS_OWNER_REVIEW_OFFLINE");
    const char* training=std::getenv("NDS_PGO_TRAINING");
    const bool connected=NDS_TITLE_ONLINE && (!NDS_TITLE_ONLINE_CHOICE || mods.online_play) && !(training && !std::strcmp(training,"1")) && !(review && offline &&
        !std::strcmp(review,"1") && !std::strcmp(offline,"1"));
    return {runner_filename_arg(), runner_execution_model_arg(), kNativePerformance,
            connected ? "on" : "off", connected ? "on" : "off", "wiimmfi"};
}

const char* runner_files_error(const std::filesystem::path& directory) {
    if (!std::filesystem::is_regular_file(directory / runner_filename_arg()))
        return "The game engine is missing. Re-extract the complete release ZIP.";
    if (!std::filesystem::is_regular_file(directory / "game.toml"))
        return "The game configuration is missing. Re-extract the complete release ZIP.";
    return nullptr;
}


struct HdChoice {
    int value;
    const char* label;
};

constexpr std::array<HdChoice, 7> kInternalResolutionChoices{{
    {1, "1x (native)"},
    {2, "2x"},
    {3, "3x"},
    {4, "4x"},
    {6, "6x (experimental)"},
    {8, "8x (experimental)"},
    {12, "12x (4K widescreen, experimental)"},
}};

constexpr std::array<HdChoice, 3> kTextureUpscaleChoices{{
    {1, "Off"},
    {2, "2x"},
    {4, "4x"},
}};

constexpr std::array<HdChoice, 4> kAntialiasingChoices{{
    {0, "Off"}, {2, "2 samples"}, {4, "4 samples"}, {8, "8 samples"},
}};

struct RendererChoice {
    const char* value;
    const char* label;
};

#if NDS_TITLE_LLE
constexpr std::array<RendererChoice, 3> kRendererChoices{{
    {"auto", "Auto"},
    {"compute", "OpenGL"},
    {"soft", "Software"},
}};
#else
constexpr std::array<RendererChoice, 2> kRendererChoices{{
    {"auto", "Auto"},
    {"compute", "OpenGL"},
}};
#endif

constexpr const char* kDefaultRendererType = NDS_TITLE_RENDERER;

struct WidescreenChoice {
    const char* value;
    const char* label;
    int width;
};

const std::vector<WidescreenChoice> kWidescreenChoices=[] {
    std::vector<WidescreenChoice> choices{
    {"adaptive", "Fit to screen", 0},
    {"fixed-4-3", "4:3", 256},
    {"fixed-5-3", "5:3", 320},
    {"fixed-2-1", "2:1", 384},
    {"fixed-21-9", "21:9", 448},
    // Round 192 * 16 / 9 to the nearest even raster width. Existing IDs/indices
    // stay stable, and the runner renders the extra geometry at this width.
    {"fixed-16-9", "16:9", 342},
    {"fixed-32-9", "32:9", 684},
    {"fixed-3-2", "3:2", 288},
    };
    choices.erase(std::remove_if(choices.begin(),choices.end(),[](const auto& choice) {
        return !NDS_TITLE_SINGLE_SCREEN && choice.width>NDS_TITLE_WIDESCREEN_MAX_WIDTH;
    }),choices.end());
    return choices;
}();

struct SensitivityChoice {
    int percent;
    const char* label;
};

constexpr std::array<SensitivityChoice, 12> kSensitivityChoices{{
    {13, "0.13x"},
    {20, "0.20x"},
    {25, "0.25x"},
    {30, "0.30x"},
    {50, "0.50x"},
    {75, "0.75x"},
    {100, "1.00x"},
    {125, "1.25x"},
    {150, "1.50x"},
    {200, "2.00x"},
    {300, "3.00x"},
    {400, "4.00x"},
}};

struct BindingChoice {
    const char* value;
    const char* label;
};

constexpr std::array<BindingChoice, 29> kBindingChoices{{
    {"None", "Unbound"},
    {"W", "W"}, {"A", "A"}, {"S", "S"}, {"D", "D"},
    {"Q", "Q"}, {"E", "E"}, {"F", "F"}, {"C", "C"},
    {"V", "V"}, {"1", "1"}, {"2", "2"}, {"3", "3"},
    {"4", "4"}, {"5", "5"}, {"6", "6"}, {"Tab", "Tab"},
    {"Space", "Space"},
    {"Left Ctrl", "Left Ctrl"}, {"Right Ctrl", "Right Ctrl"},
    {"Left Shift", "Left Shift"}, {"Right Shift", "Right Shift"},
    {"Mouse Left", "Mouse Left"}, {"Mouse Right", "Mouse Right"},
    {"Mouse Middle", "Mouse Middle"}, {"Mouse 4", "Mouse 4"},
    {"Mouse 5", "Mouse 5"},
    {"Return", "Enter"}, {"Backspace", "Backspace"},
}};

struct BindingOption {
    const char* id;
    const char* label;
    const char* group;
    const char* default_value;
};

const std::vector<BindingOption> kBindingOptions = NDS_TITLE_KEYBOARD_ACTIONS;

// Gamepad rows: the same actions, bound to pad buttons and passed to the
// runner as --mph-pad-bind-<action>. The runner id is this id without the
// "pad-" prefix.
const std::vector<BindingOption> kPadBindingOptions = NDS_TITLE_GAMEPAD_ACTIONS;

ModState::ModState() {
    for (const auto& option : kBindingOptions) action_bindings.emplace(option.id, option.default_value);
    for (const auto& option : kPadBindingOptions) action_bindings.emplace(option.id, option.default_value);
}


constexpr std::array<BindingChoice, 17> kPadChoices{{
    {"None", "Unbound"},
    {"Pad A", "A"}, {"Pad B", "B"}, {"Pad X", "X"}, {"Pad Y", "Y"},
    {"Pad LB", "Left bumper"}, {"Pad RB", "Right bumper"},
    {"Pad LT", "Left trigger"}, {"Pad RT", "Right trigger"},
    {"Pad L3", "Left stick click"}, {"Pad R3", "Right stick click"},
    {"Pad Up", "D-pad up"}, {"Pad Down", "D-pad down"},
    {"Pad Left", "D-pad left"}, {"Pad Right", "D-pad right"},
    {"Pad Start", "Start"}, {"Pad Back", "Back / Select"},
}};

// Until settings version 14 a controller could not move the touch cursor, so
// every launcher saved its button as unbound whether or not the player had
// looked at it. Give those profiles the title's button once, unless something
// else already uses it. An unbind saved from version 14 on is kept.
void adopt_touch_cursor_button(ModState& state) {
    for (const BindingOption& cursor : kPadBindingOptions) {
        if (std::strcmp(cursor.id, "pad-virtual-stylus") != 0) continue;
        const std::string wanted = cursor.default_value;
        std::string& saved = state.action_bindings.at(cursor.id);
        if (saved != "None" || wanted == "None") return;
        for (const BindingOption& other : kPadBindingOptions)
            if (state.action_bindings.at(other.id) == wanted) return;
        // Plain DS buttons are stored as button+1; a stick click is the only
        // default a title uses here that they could also hold.
        const int code = wanted == "Pad L3" ? 8 : wanted == "Pad R3" ? 9 : 0;
        if (code && nds_binding_mask(state.gamepad_bindings, code)) return;
        saved = wanted;
        return;
    }
}

// EXACTLY the runner's nds_validate_player_name() rule set
// (runner/src/firmware_user_settings.cpp): 1..10 characters, letters,
// digits, spaces and a fixed punctuation set, no leading/trailing space.
// Duplicated rather than shared because the launcher links no runner code;
// if one side changes, change both. Nothing here truncates -- an invalid
// persisted value is dropped, never silently reshaped into a different name
// than the player asked for.
bool valid_player_name(const std::string& name) {
    static const char kExtraAllowed[] = " -_.,!?'()[]{}+=@#&*:;/";
    if (name.empty() || name.size() > 10) return false;
    if (name.front() == ' ' || name.back() == ' ') return false;
    for (const char c : name) {
        const unsigned char u = static_cast<unsigned char>(c);
        const bool alnum = (u >= '0' && u <= '9') ||
                           (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z');
        if (alnum) continue;
        if (c != '\0' && std::strchr(kExtraAllowed, c) != nullptr) continue;
        return false;
    }
    return true;
}

// Read-only console identity: the per-install MAC the runner generates and
// persists next to the BIOS dumps on the first no-dumps launch. Formatted
// for display only -- the launcher never edits it (a hand-typed MAC could
// be multicast, which is never a valid station address). Empty when the
// file does not exist yet, i.e. before the first generated-firmware launch,
// or when the player selected retail dumps (which carry their console's own
// real MAC and are left untouched, LLE-faithful).
std::filesystem::path bios_dir_from_setting(const char* setting);

std::string read_identity_mac(const std::filesystem::path& bios_dir) {
    std::ifstream file(bios_dir / "generated-identity.bin", std::ios::binary);
    if (!file) return {};
    unsigned char mac[6]{};
    file.read(reinterpret_cast<char*>(mac), sizeof(mac));
    if (file.gcount() != static_cast<std::streamsize>(sizeof(mac))) return {};
    char text[32];
    std::snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return text;
}

std::filesystem::path firmware_state_path(
    const std::filesystem::path& settings_path, bool generated) {
    return settings_path.parent_path() /
           (generated ? "firmware-generated.bin" : "firmware-retail.bin");
}

std::filesystem::path diagnostics_dir_path(
    const std::filesystem::path& data_dir) {
    return data_dir / "diagnostics";
}

std::string read_firmware_state_mac(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return {};
    file.seekg(0x36, std::ios::beg);
    unsigned char mac[6]{};
    file.read(reinterpret_cast<char*>(mac), sizeof(mac));
    if (file.gcount() != static_cast<std::streamsize>(sizeof(mac)) ||
        (mac[0] & 0x01u))
        return {};
    char text[32];
    std::snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return text;
}

template <size_t N>
void copy_text(char (&target)[N], const char* source) {
    std::snprintf(target, N, "%s", source ? source : "");
}

std::filesystem::path mod_settings_path() {
#ifdef _WIN32
    if (const char* appdata = std::getenv("APPDATA")) {
        return std::filesystem::path(appdata) /
               NDS_TITLE_PROFILE / "mods.ini";
    }
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME")) {
        if (xdg[0]) {
            return std::filesystem::path(xdg) /
                   NDS_TITLE_PROFILE / "mods.ini";
        }
    }
    if (const char* home = std::getenv("HOME")) {
        if (home[0]) {
            return std::filesystem::path(home) / ".config" /
                   NDS_TITLE_PROFILE / "mods.ini";
        }
    }
#endif
    return std::filesystem::temp_directory_path() /
           NDS_TITLE_PROFILE "-mods.ini";
}

bool is_renderer_choice(const char* value) {
    if (!value) return false;
    for (const RendererChoice& choice : kRendererChoices) {
        if (std::strcmp(choice.value, value) == 0) return true;
    }
    return false;
}

int renderer_type_to_settings_index(const char* value) {
    if (!value) value = kDefaultRendererType;
    for (size_t i = 0; i < kRendererChoices.size(); ++i) {
        if (std::strcmp(kRendererChoices[i].value, value) == 0)
            return static_cast<int>(i);
    }
    return renderer_type_to_settings_index(kDefaultRendererType);
}

const char* settings_index_to_renderer_type(int index) {
    if (index < 0 || index >= static_cast<int>(kRendererChoices.size()))
        return kDefaultRendererType;
    return kRendererChoices[static_cast<size_t>(index)].value;
}

const char* runner_renderer_policy_arg(const ModState& state) {
    return is_renderer_choice(state.renderer_type.c_str())
        ? state.renderer_type.c_str()
        : "auto";
}

bool is_widescreen_choice(const char* value) {
    if (!value) return false;
    for (const WidescreenChoice& choice : kWidescreenChoices) {
        if (std::strcmp(choice.value, value) == 0) return true;
    }
    return false;
}

bool is_widescreen_feature(const char* package_id, const char* feature_id) {
    return ((std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-widescreen") == 0 ||
             std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-adaptive-widescreen") == 0) &&
            (std::strcmp(feature_id, "widescreen") == 0 ||
             std::strcmp(feature_id, "adaptive-widescreen") == 0));
}

void reset_prime_gamepad_defaults(ModState* state) {
    if (!state) return;
    state->pad_aim_sensitivity = 100;
    for (const BindingOption& option : kPadBindingOptions)
        state->action_bindings.at(option.id) = option.default_value;
}

const WidescreenChoice& widescreen_choice(const ModState& state) {
    for (const WidescreenChoice& choice : kWidescreenChoices) {
        if (state.widescreen_mode == choice.value) return choice;
    }
    return kWidescreenChoices[0];
}

const char* widescreen_status(const ModState& state) {
    return state.adaptive_widescreen ? widescreen_choice(state).label
                                     : "Disabled";
}

int runner_widescreen_width_arg(const ModState& state) {
    return state.adaptive_widescreen ? widescreen_choice(state).width : 0;
}

std::wstring widen(const char* source);

struct ScopedRendererEnv {
#ifdef _WIN32
    std::wstring previous;
    bool had_previous = false;

    explicit ScopedRendererEnv(const char* value) {
        wchar_t buffer[64]{};
        constexpr DWORD capacity =
            static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
        const DWORD len = GetEnvironmentVariableW(
            L"NDS_3D_RENDERER", buffer, capacity);
        had_previous = len > 0 && len < capacity;
        if (had_previous) previous = buffer;
        SetEnvironmentVariableW(L"NDS_3D_RENDERER",
                                widen(value ? value : "auto").c_str());
    }

    ~ScopedRendererEnv() {
        SetEnvironmentVariableW(
            L"NDS_3D_RENDERER",
            had_previous ? previous.c_str() : nullptr);
    }
#else
    std::string previous;
    bool had_previous = false;

    explicit ScopedRendererEnv(const char* value) {
        if (const char* existing = std::getenv("NDS_3D_RENDERER")) {
            previous = existing;
            had_previous = true;
        }
        setenv("NDS_3D_RENDERER", value ? value : "auto", 1);
    }

    ~ScopedRendererEnv() {
        if (had_previous)
            setenv("NDS_3D_RENDERER", previous.c_str(), 1);
        else
            unsetenv("NDS_3D_RENDERER");
    }
#endif
};

std::filesystem::path first_adjacent_rom(const std::filesystem::path& dir) {
    std::error_code error;
    std::filesystem::directory_iterator it(dir, error);
    const std::filesystem::directory_iterator end;
    for (; !error && it != end; it.increment(error)) {
        if (!it->is_regular_file(error)) continue;
        const std::string ext = it->path().extension().string();
        if (NDS_TITLE_FIRMWARE ? (it->path().filename() == NDS_TITLE_ROM_NAME) :
            (ext == ".nds" || ext == ".NDS" || ext == ".srl" || ext == ".SRL")) {
            return it->path();
        }
    }
    return {};
}

void load_mod_state(ModState& state) {
    std::ifstream file(state.settings_path);
    std::string line;
    int settings_version = 0;
    bool saw_mouse_sensitivity = false;
    bool saw_virtual_stylus_sensitivity = false;
    bool saw_hd_rendering = false, saw_internal_resolution = false;
    while (std::getline(file, line)) {
        const size_t equals = line.find('=');
        if (equals == std::string::npos) continue;
        std::string key = line.substr(0, equals);
        for (const auto& alias : std::initializer_list<std::pair<const char*,const char*>> NDS_TITLE_SETTINGS_ALIASES)
            if (key == alias.first) {key = alias.second;break;}
        const std::string value = line.substr(equals + 1);
        if (key == "settings_version") {
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == '\0' && parsed >= 0)
                settings_version = static_cast<int>(parsed);
        } else if (key == "wireless_online_play") {
            if (NDS_TITLE_ONLINE_CHOICE)
                state.online_play = value == "true";
        } else if (key == "virtual_stylus") {
            char* end = nullptr;const long parsed=std::strtol(value.c_str(),&end,10);
            if(end&&end!=value.c_str()&&!*end&&parsed>=-1&&parsed<=1)
                state.virtual_stylus=static_cast<int>(parsed);
        } else if (key == "virtual_stylus_key_bind" || key == "virtual_stylus_tap_key_bind" ||
                   key == "virtual_stylus_pad_hold_bind" || key == "virtual_stylus_pad_tap_bind") {
            const bool pad=key.find("_pad_")!=std::string::npos;
            const unsigned index=key.find("_tap_")!=std::string::npos?1:0;
            char* end=nullptr;const long parsed=std::strtol(value.c_str(),&end,10);
            if(end&&end!=value.c_str()&&!*end&&parsed>=0&&parsed<=511&&nds_valid_binding(static_cast<int>(parsed),pad))
                (pad?state.virtual_stylus_pad:state.virtual_stylus_keys)[index]=static_cast<int>(parsed);
        } else if (key == "adaptive_widescreen") {
            state.adaptive_widescreen = value != "false" && value != "0";
        } else if (key == "widescreen_mode") {
            if (is_widescreen_choice(value.c_str()))
                state.widescreen_mode = value;
        } else if (key == "hd_rendering") {
            state.hd_rendering = value == "true";
            saw_hd_rendering = true;
        } else if (key == "internal_resolution") {
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == 0 && parsed >= 1 && parsed <= 12) {
                state.internal_resolution = static_cast<int>(parsed);
                saw_internal_resolution = true;
            }
        } else if (key == "hd_antialiasing") {
            if (value == "0" || value == "2" || value == "4" || value == "8")
                state.hd_antialiasing = std::stoi(value);
        } else if (key == "texture_upscale") {
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == 0 &&
                (parsed == 1 || parsed == 2 || parsed == 4))
                state.texture_upscale = static_cast<int>(parsed);
        } else if (key == "single_screen") {
            state.single_screen = NDS_TITLE_SINGLE_SCREEN && value == "true";
        } else if (key == "frame_interpolation") {
            // Validated both ways: a hand-edited mods.ini with anything
            // other than true/false keeps the default rather than being
            // read as an enable.
            if (value == "true" || value == "false")
                state.frame_interpolation = value == "true";
        } else if (key == "keyboard_bindings") {
            nds_parse_bindings(value, false, &state.keyboard_bindings);
        } else if (key == "gamepad_bindings") {
            nds_parse_bindings(value, true, &state.gamepad_bindings);
        } else if (key == "window_scale") {
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == 0 && parsed >= 1 && parsed <= 6)
                state.window_scale = static_cast<int>(parsed);
        } else if (key == "display_layout") {
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == 0 && parsed >= 0 && parsed < nds_launcher_screen_layout_count(kPipCapabilities))
                state.display_layout = static_cast<int>(parsed);
        } else if (key == "fullscreen") {
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == 0 && parsed >= 0 && parsed <= 2)
                state.fullscreen = static_cast<int>(parsed);
        } else if (key == "screen_gap") {
            state.screen_gap = value;
        } else if (key == "screen_gap_size") {
            state.screen_gap_size = value;
        } else if (key == "linear_filter") {
            if (value == "true" || value == "1")
                state.linear_filter = true;
            else if (value == "false" || value == "0")
                state.linear_filter = false;
        } else if (key == "automatic_quality") {
            // Retired: Automatic Quality was removed. A value saved by an
            // older launcher is ignored and dropped on the next save.
        } else if (key == "supersampling") {
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == 0 && parsed >= 1 && parsed <= 4)
                state.supersampling = static_cast<int>(parsed);
        } else if (key == "antialiasing") {
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == 0 &&
                (parsed == 0 || parsed == 2 || parsed == 4 || parsed == 8))
                state.antialiasing = static_cast<int>(parsed);
        } else if (key == "volume") {
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == 0 && parsed >= 0 && parsed <= 100)
                state.volume = static_cast<int>(parsed);
        } else if (key == "player_src") {
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == 0 && parsed >= 0 && parsed <= 2)
                state.player_src = static_cast<int>(parsed);
        } else if (key == "player_gamepad_guid") {
            state.player_gamepad_guid = value;
        } else if (key == "mouse_aim") {
            state.mouse_aim = value != "false";
        } else if (key == "mouse_sensitivity") {
            saw_mouse_sensitivity = true;
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == '\0' && parsed >= 10 && parsed <= 400)
                state.mouse_sensitivity = static_cast<int>(parsed);
        } else if (key == "mouse_invert_y") {
            state.mouse_invert_y = value == "true";
        } else if (key == "cross_window_mouse_capture") {
            state.cross_window_mouse_capture = value == "true";
        } else if (key == "prime_controls") {
            state.prime_controls = value != "false";
        } else if (key == "diagnostics") {
            state.diagnostics = value != "false" && value != "0";
        } else if (key == "renderer_type") {
            if (is_renderer_choice(value.c_str()))
                state.renderer_type = value;
        } else if (key == "rom_path") {
            // Kept verbatim. Existence is checked at use, not here: a dump on
            // removable media that is absent this launch should not erase the
            // remembered pick.
            state.rom_path = value;
        } else if (key == "bios_path") {
            state.bios_path = value;
        } else if (key == "biosnds7_path") {
            state.bios7_path = value;
        } else if (key == "biosnds9_path") {
            state.bios9_path = value;
        } else if (key == "player_name_override") {
            // Legacy key from the short-lived mods-page identity row;
            // ignored (the dashboard field's emptiness is the only gate).
        } else if (key == "player_name") {
            // A present-but-empty value is a deliberate clear (firmware
            // default), distinct from a missing key (the "ndsrecomp"
            // default). An unrepresentable value is dropped to empty, not
            // repaired: the runner would refuse it anyway, and a silently
            // altered name is worse than no name at all.
            state.player_name = valid_player_name(value) ? value
                                                         : std::string();
        } else if (key == "virtual_stylus_sensitivity") {
            saw_virtual_stylus_sensitivity = true;
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == '\0' && parsed >= 10 && parsed <= 400)
                state.virtual_stylus_sensitivity = static_cast<int>(parsed);
        } else if (key == "pad_aim_sensitivity") {
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (end && *end == '\0' && parsed >= 10 && parsed <= 400)
                state.pad_aim_sensitivity = static_cast<int>(parsed);
        } else {
            for (const BindingOption& option : kBindingOptions) {
                if (key == option.id) {
                    state.action_bindings.at(option.id) = value;
                    break;
                }
            }
            for (const BindingOption& option : kPadBindingOptions) {
                if (key == option.id) {
                    state.action_bindings.at(option.id) = value;
                    break;
                }
            }
        }
    }
    // Older launchers represented the HD toggle by resolution alone.
    if (!settings_version && saw_internal_resolution && !saw_hd_rendering)
        state.hd_rendering = state.internal_resolution > 1;
    if (settings_version < 2) {
        if (saw_mouse_sensitivity && state.mouse_sensitivity == 100)
            state.mouse_sensitivity = 30;
        if (saw_virtual_stylus_sensitivity &&
            state.virtual_stylus_sensitivity == 100) {
            state.virtual_stylus_sensitivity = 20;
        }
    }
    if (settings_version < 8 && state.renderer_type == "auto")
        state.renderer_type = kDefaultRendererType;
    if (settings_version < 10 && saw_mouse_sensitivity &&
        state.mouse_sensitivity == 30) {
        state.mouse_sensitivity = 20;
    }
    if (settings_version < 11 && saw_mouse_sensitivity &&
        state.mouse_sensitivity == 20) {
        state.mouse_sensitivity = 13;
    }
    if (settings_version < 14) adopt_touch_cursor_button(state);
    state.mouse_aim = state.prime_controls;
}

bool save_mod_state(ModState& state) {
    std::error_code error;
    std::filesystem::create_directories(
        state.settings_path.parent_path(), error);
    if (error) {
        state.last_error = "Could not create launcher settings directory: " +
                           error.message();
        return false;
    }
    const std::filesystem::path temporary =
        state.settings_path.string() + ".tmp";
    {
        std::ofstream file(temporary, std::ios::trunc);
        if (!file) {
            state.last_error = "Could not write launcher mod settings.";
            return false;
        }
        file << "settings_version=14\n";
        if (NDS_TITLE_ONLINE_CHOICE)
            file << "wireless_online_play=" << (state.online_play ? "true" : "false") << '\n';
        file << "virtual_stylus=" << state.virtual_stylus << '\n'
             << "virtual_stylus_key_bind=" << state.virtual_stylus_keys[0] << '\n'
             << "virtual_stylus_tap_key_bind=" << state.virtual_stylus_keys[1] << '\n'
             << "virtual_stylus_pad_hold_bind=" << state.virtual_stylus_pad[0] << '\n'
             << "virtual_stylus_pad_tap_bind=" << state.virtual_stylus_pad[1] << '\n';
        file << "adaptive_widescreen="
             << (state.adaptive_widescreen ? "true" : "false") << '\n'
             << "widescreen_mode=" << widescreen_choice(state).value << '\n'
             << "hd_rendering="
             << (state.hd_rendering ? "true" : "false") << '\n'
             << "internal_resolution=" << state.internal_resolution << '\n'
             << "texture_upscale=" << state.texture_upscale << '\n'
             << "hd_antialiasing=" << state.hd_antialiasing << '\n'
             << (NDS_TITLE_SINGLE_SCREEN ? (state.single_screen ? "single_screen=true\n" : "single_screen=false\n") : "")
             << "frame_interpolation="
             << (state.frame_interpolation ? "true" : "false") << '\n'
             << "window_scale=" << state.window_scale << '\n'
             << "keyboard_bindings=" << nds_format_bindings(state.keyboard_bindings) << '\n'
             << "gamepad_bindings=" << nds_format_bindings(state.gamepad_bindings) << '\n'
             << "display_layout=" << state.display_layout << '\n'
             << "fullscreen=" << state.fullscreen << '\n'
             << "linear_filter="
             << (state.linear_filter ? "true" : "false") << '\n'
             << "supersampling=" << state.supersampling << '\n'
             << "antialiasing=" << state.antialiasing << '\n'
             << "volume=" << state.volume << '\n'
             << "player_src=" << state.player_src << '\n'
             << "player_gamepad_guid=" << state.player_gamepad_guid << '\n'
             << "mouse_aim=" << (state.prime_controls ? "true" : "false")
             << '\n'
             << "mouse_sensitivity=" << state.mouse_sensitivity << '\n'
             << "mouse_invert_y="
             << (state.mouse_invert_y ? "true" : "false") << '\n'
             << "cross_window_mouse_capture="
             << (state.cross_window_mouse_capture ? "true" : "false")
             << '\n'
             << "prime_controls="
             << (state.prime_controls ? "true" : "false") << '\n'
             << "diagnostics="
             << (state.diagnostics ? "true" : "false") << '\n'
             << "renderer_type=" << runner_renderer_policy_arg(state)
             << '\n'
             << "virtual_stylus_sensitivity="
             << state.virtual_stylus_sensitivity << '\n'
             << "pad_aim_sensitivity=" << state.pad_aim_sensitivity << '\n'
             << "rom_path=" << state.rom_path << '\n'
             << "bios_path=" << state.bios_path << '\n'
             << "biosnds7_path=" << state.bios7_path << '\n'
             << "biosnds9_path=" << state.bios9_path << '\n'
             << "player_name=" << state.player_name << '\n';
        if (!state.screen_gap.empty()) file << "screen_gap=" << state.screen_gap << '\n';
        if (!state.screen_gap_size.empty()) file << "screen_gap_size=" << state.screen_gap_size << '\n';
        for (const BindingOption& option : kBindingOptions)
            file << option.id << "=" << state.action_bindings.at(option.id) << '\n';
        for (const BindingOption& option : kPadBindingOptions)
            file << option.id << "=" << state.action_bindings.at(option.id) << '\n';
        if (!file) {
            state.last_error = "Could not finish launcher mod settings.";
            return false;
        }
    }
#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), state.settings_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        state.last_error = "Could not replace launcher mod settings.";
        std::filesystem::remove(temporary, error);
        return false;
    }
#else
    std::filesystem::rename(temporary, state.settings_path, error);
    if (error) {
        state.last_error = "Could not replace launcher mod settings: " +
                           error.message();
        std::filesystem::remove(temporary, error);
        return false;
    }
#endif
    state.last_error.clear();
    return true;
}

// The online identity is NOT a mod: it lives on the dashboard's ONLINE
// card (GameInfo.has_player_name + the NDS profile's "identity" panel),
// directly under the controller card.
const std::vector<int>& visible_features() {
    static const std::vector<int> features = [] {
        std::vector<int> out;
        if (NDS_TITLE_WIDESCREEN) out.push_back(0);
        if (NDS_TITLE_PRIME_CONTROLS) out.push_back(1);
        if (NDS_TITLE_HD_RENDERING) out.push_back(2);
        out.push_back(3); // Recording is provided for every title.
        if (NDS_TITLE_SINGLE_SCREEN) out.push_back(6);
        if (NDS_TITLE_FRAME_INTERPOLATION) out.push_back(4);
        if (NDS_TITLE_ONLINE_CHOICE) out.push_back(5);
        return out;
    }();
    return features;
}
int mod_feature_count(void* context) {
    auto* state=static_cast<ModState*>(context);
    return static_cast<int>(visible_features().size()+(state&&state->catalog?rmod_feature_count(state->catalog):0));
}

int mod_feature_get(void* context, int index,
                    RecompLauncherCModFeature* output) {
    if (!context || !output || index < 0 || index >= mod_feature_count(context)) return 0;
    if(static_cast<size_t>(index)>=visible_features().size()) {
        auto* state=static_cast<ModState*>(context);rmod_feature_info info{};
        if(!rmod_feature_at(state->catalog,index-visible_features().size(),&info))return 0;
        std::memset(output,0,sizeof(*output));
        copy_text(output->id,info.feature_id);copy_text(output->package_id,info.package_id);
        copy_text(output->package_name,info.package_id);copy_text(output->name,info.name);
        copy_text(output->description,info.description);copy_text(output->group,"Installed mods");
#if defined(RMOD_CATALOG_QUERY_API)
        rmod_feature_details details{};
        if(rmod_feature_details_get(state->catalog,info.package_id,info.feature_id,&details)) {
            copy_text(output->package_name,details.package_name);
            copy_text(output->package_version,details.package_version);
            copy_text(output->author,details.author);copy_text(output->group,details.group);
            output->option_count=static_cast<int>(details.option_count);
            output->channel=!std::strcmp(details.channel,"developer")?RECOMP_MOD_CHANNEL_DEVELOPER:
                !std::strcmp(details.channel,"experimental")?RECOMP_MOD_CHANNEL_EXPERIMENTAL:RECOMP_MOD_CHANNEL_STABLE;
        }
#endif
        output->enabled=info.enabled;
        for(size_t n=0;n<rmod_diagnostic_count(state->catalog);++n) {
            rmod_diagnostic_info diagnostic{};
            if(rmod_diagnostic_at(state->catalog,n,&diagnostic) &&
               !std::strcmp(diagnostic.package_id,info.package_id) &&
               !std::strcmp(diagnostic.feature_id,info.feature_id)) {
                output->has_error=1;copy_text(output->status,diagnostic.message);break;
            }
        }
        return 1;
    }
    index = visible_features()[index];
    const auto* state = static_cast<const ModState*>(context);
    std::memset(output, 0, sizeof(*output));
    if (index == 0) {
        copy_text(output->id, "widescreen");
        copy_text(output->package_id, NDS_TITLE_MOD_PREFIX "-widescreen");
        copy_text(output->package_version, "0.1.0");
        copy_text(output->package_name, "Widescreen");
        copy_text(output->name, "Widescreen");
        copy_text(output->author, "ndsrecomp");
        copy_text(
            output->description,
            std::strcmp(NDS_TITLE_ADAPTIVE, "both") == 0 ?
            "Fits both screens to their windows. Supported 3D scenes show more at the sides. "
            "2D scenes and menus can keep their original width." :
            "Expands the upper gameplay screen and anchors its HUD while "
            "keeping the lower touchscreen native and clickable.");
        copy_text(output->group, "Display enhancements");
        copy_text(output->status, widescreen_status(*state));
        output->enabled = state->adaptive_widescreen ? 1 : 0;
        output->option_count = 1;
    } else if (index == 2) {
        copy_text(output->id, "hd-rendering");
        copy_text(output->package_id, NDS_TITLE_MOD_PREFIX "-hd-rendering");
        copy_text(output->package_version, "0.1.0");
        copy_text(output->package_name, "HD Rendering");
        copy_text(output->name, "HD Rendering");
        copy_text(output->author, "ndsrecomp");
        copy_text(
            output->description,
            kNativeGlPreview
            ? "Renders the 3D engine at higher internal resolution. The "
              "2D layers stay at the DS resolution."
            : "Renders the 3D engine above one sample per DS pixel and "
            "filters decoded textures, so the widescreen image gains detail "
            "instead of just area. The 2D layers stay native, exactly as the "
            "hardware draws them.");
        copy_text(output->source_name, kNativeGlPreview ? "melonDS" : "Hyllian xBR-lv2 (MIT)");
        copy_text(output->source_url,
                  kNativeGlPreview ? "https://github.com/melonDS-emu/melonDS"
                                   : "https://github.com/libretro/glsl-shaders");
        copy_text(output->group, "Display enhancements");
        copy_text(output->status,
                  state->hd_rendering ? "Enabled" : "Disabled");
        output->enabled = state->hd_rendering ? 1 : 0;
        output->option_count = kNativeGlPreview ? 2 : 3;
    } else if (index == 6) {
        copy_text(output->id, "single-screen");
        copy_text(output->package_id, NDS_TITLE_MOD_PREFIX "-single-screen");
        copy_text(output->package_version, "0.1.0");
        copy_text(output->package_name, "Single Screen");
        copy_text(output->name, "Single Screen");
        copy_text(output->author, "ndsrecomp");
        copy_text(output->description, NDS_TITLE_SINGLE_SCREEN_DESCRIPTION);
        copy_text(output->group, "Display enhancements");
        copy_text(output->status, state->single_screen ? "Enabled" : "Disabled");
        output->enabled = state->single_screen;
    } else if (index == 4) {
        copy_text(output->id, "frame-interpolation");
        copy_text(output->package_id, NDS_TITLE_MOD_PREFIX "-frame-interpolation");
        copy_text(output->package_version, "0.1.0");
        copy_text(output->package_name, NDS_TITLE_STACKED_BLEND ?
                  "Frame Blending" : "Frame Interpolation");
        copy_text(output->name, NDS_TITLE_STACKED_BLEND ?
                  "Frame Blending (stacked)" : "Frame Interpolation (experimental)");
        copy_text(output->author, "ndsrecomp");
        copy_text(
            output->description,
            NDS_TITLE_STACKED_BLEND ?
            "Choose Stacked in Display settings on a 100 Hz or faster screen. "
            "Blends adjacent frames without changing game speed. Fast motion may leave trails. "
            "Separate windows and picture-in-picture keep the original frame rate." :
            "Presentation-only smoothing for 120 Hz and faster displays. "
            "Blends between finished DS frames on the way to the screen; "
            "game logic, timing, and multiplayer are unaffected. May ghost "
            "fast motion. NOT available in split-screen (separate window) "
            "mode with the OpenGL renderer, and has no effect on 60 Hz "
            "displays. Use stacked layout (or the Software renderer) to "
            "enable it.");
        copy_text(output->group, "Display enhancements");
        copy_text(output->status,
                  !state->frame_interpolation ? "Disabled" :
                  NDS_TITLE_STACKED_BLEND && state->display_layout != 0 ? "Requires Stacked" : "Enabled");
        output->enabled = state->frame_interpolation ? 1 : 0;
    } else if (index == 3) {
        copy_text(output->id, "diagnostics");
        copy_text(output->package_id, NDS_TITLE_MOD_PREFIX "-diagnostics");
        copy_text(output->package_version, "0.1.0");
        copy_text(output->package_name, "Diagnostics");
        copy_text(output->name, "Diagnostics");
        copy_text(output->author, "ndsrecomp");
        copy_text(
            output->description,
            "Writes performance, coverage, and dispatch-miss diagnostics "
            "that can be attached to bug reports.");
        copy_text(output->group, "Testing");
        copy_text(output->status,
                  state->diagnostics ? "Enabled" : "Disabled");
        output->enabled = state->diagnostics ? 1 : 0;
    } else if (index == 5) {
        copy_text(output->id, "online-play");
        copy_text(output->package_id, NDS_TITLE_MOD_PREFIX "-online-play");
        copy_text(output->package_version, "0.1.0");
        copy_text(output->package_name, "Online play");
        copy_text(output->name, "Online play");
        copy_text(output->description, "Enable Nintendo Wi-Fi Connection services. Restart the game to apply.");
        copy_text(output->author, "ndsrecomp");
        copy_text(output->group, "Connectivity");
        copy_text(output->status, state->online_play ? "Enabled" : "Offline");
        output->enabled = state->online_play;
    } else {
        copy_text(output->id, "prime-controls");
        copy_text(output->package_id, NDS_TITLE_MOD_PREFIX "-prime-controls");
        copy_text(output->package_version, "0.1.0");
        copy_text(output->package_name, NDS_TITLE_CONTROLS_NAME);
        copy_text(output->name, NDS_TITLE_CONTROLS_NAME);
        copy_text(output->author, NDS_TITLE_CONTROLS_AUTHOR);
        copy_text(
            output->description,
            "Maps keyboard and mouse actions to the game's "
            "touchscreen helpers and DS buttons using melonPrimeDS defaults.");
        copy_text(output->source_name, NDS_TITLE_CONTROLS_SOURCE);
        copy_text(output->source_url,
                  NDS_TITLE_CONTROLS_URL);
        copy_text(output->group, "Controls");
        copy_text(output->status,
                  state->prime_controls
                      ? "Enabled - click top screen to capture"
                      : "Disabled");
        output->enabled = state->prime_controls ? 1 : 0;
        output->option_count =
            5 + static_cast<int>(kBindingOptions.size()) +
            static_cast<int>(kPadBindingOptions.size()) + 1;
        output->camera_controls = 1;
    }
    return 1;
}

int mod_feature_enable(void* context, const char* package_id,
                       const char* feature_id, int enabled) {
    if (!context || !package_id || !feature_id) return 0;
    auto* state = static_cast<ModState*>(context);
    if (NDS_TITLE_ONLINE_CHOICE && std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-online-play") == 0 &&
        std::strcmp(feature_id, "online-play") == 0) {
        state->online_play = enabled != 0;
        return 1;
    }
    if (is_widescreen_feature(package_id, feature_id)) {
        state->adaptive_widescreen = enabled != 0;
        if (state->adaptive_widescreen &&
            !is_widescreen_choice(state->widescreen_mode.c_str())) {
            state->widescreen_mode = "adaptive";
        }
        return 1;
    }
    if (std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-prime-controls") == 0 &&
        std::strcmp(feature_id, "prime-controls") == 0) {
        state->prime_controls = enabled != 0;
        state->mouse_aim = state->prime_controls;
        return 1;
    }
    if (std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-hd-rendering") == 0 &&
        std::strcmp(feature_id, "hd-rendering") == 0) {
        state->hd_rendering = enabled != 0;
        return 1;
    }
    if (NDS_TITLE_SINGLE_SCREEN && std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-single-screen") == 0 &&
        std::strcmp(feature_id, "single-screen") == 0) {
        state->single_screen = enabled != 0;
        return 1;
    }
    if (std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-frame-interpolation") == 0 &&
        std::strcmp(feature_id, "frame-interpolation") == 0) {
        state->frame_interpolation = enabled != 0;
        return 1;
    }
    if (std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-diagnostics") == 0 &&
        std::strcmp(feature_id, "diagnostics") == 0) {
        state->diagnostics = enabled != 0;
        return 1;
    }
    return 0;
}

bool is_binding_choice(const char* value) {
    if (!value) return false;
    for (const BindingChoice& choice : kBindingChoices) {
        if (std::strcmp(choice.value, value) == 0) return true;
    }
    return false;
}

int mod_feature_option_get(void* context, const char* package_id,
                           const char* feature_id, int index,
                           RecompLauncherCModOption* output) {
    if (!context || !package_id || !feature_id || !output || index < 0)
        return 0;
    if (is_widescreen_feature(package_id, feature_id)) {
        if (index != 0) return 0;
        const auto* state = static_cast<const ModState*>(context);
        std::memset(output, 0, sizeof(*output));
        copy_text(output->id, "widescreen-mode");
        copy_text(output->label, "Mode");
        copy_text(output->description,
                  "Fit to screen follows the window. Fixed ratios keep a specific aspect ratio.");
        copy_text(output->group, "Aspect ratio");
        copy_text(output->value, widescreen_choice(*state).value);
        copy_text(output->default_value, NDS_TITLE_WIDESCREEN_MODE);
        output->type = RECOMP_MOD_OPTION_CHOICE;
        output->choice_count = static_cast<int>(kWidescreenChoices.size());
        return 1;
    }
    if (std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-hd-rendering") == 0 &&
        std::strcmp(feature_id, "hd-rendering") == 0) {
        if (index > (kNativeGlPreview ? 1 : 2)) return 0;
        const auto* hd = static_cast<const ModState*>(context);
        std::memset(output, 0, sizeof(*output));
        if (index == (kNativeGlPreview ? 1 : 2)) {
            copy_text(output->id, "antialiasing");
            copy_text(output->label, "Anti-aliasing (SSAA)");
            copy_text(output->description, "Smooths 3D edges using the higher-resolution image. Use 4x internal resolution for best results; HUD text stays sharp. Restart the game to apply.");
            std::snprintf(output->value, sizeof(output->value), "%d", hd->hd_antialiasing);
            copy_text(output->default_value, "8");
            output->type = RECOMP_MOD_OPTION_CHOICE;
            output->choice_count = static_cast<int>(kAntialiasingChoices.size());
            return 1;
        }
        if (index == 0) {
            copy_text(output->id, "internal-resolution");
            copy_text(output->label, "Internal resolution");
            copy_text(output->description,
                      "Sample density of the 3D engine. Costs GPU time and "
                      "VRAM; 2D layers are unaffected. Above 4x is experimental. "
                      "12x supports a 4K widescreen view; lower this if play slows down.");
            copy_text(output->group, "Resolution");
            std::snprintf(output->value, sizeof(output->value), "%d",
                          hd->internal_resolution);
            copy_text(output->default_value, "4");
            output->type = RECOMP_MOD_OPTION_CHOICE;
            output->choice_count =
                static_cast<int>(kInternalResolutionChoices.size());
            return 1;
        }
        copy_text(output->id, "texture-upscale");
        copy_text(output->label, "Texture upscaling");
        copy_text(output->description,
                  "Filters each decoded DS texture once when it enters the "
                  "cache, so higher internal resolution shows detail rather "
                  "than larger texels.");
        copy_text(output->group, "Textures");
        std::snprintf(output->value, sizeof(output->value), "%d",
                      hd->texture_upscale);
        copy_text(output->default_value, "2");
        output->type = RECOMP_MOD_OPTION_CHOICE;
        output->choice_count =
            static_cast<int>(kTextureUpscaleChoices.size());
        return 1;
    }
    if (std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-prime-controls") != 0 ||
        std::strcmp(feature_id, "prime-controls") != 0 ||
        index >= 5 + static_cast<int>(kBindingOptions.size()) +
                     static_cast<int>(kPadBindingOptions.size()) + 1) {
        return 0;
    }
    const auto* state = static_cast<const ModState*>(context);
    std::memset(output, 0, sizeof(*output));
    if (index == 0) {
        copy_text(output->id, "aim-sensitivity");
        copy_text(output->label, "Aim sensitivity");
        copy_text(output->description,
                  "Multiplier for relative camera motion.");
        copy_text(output->group, "Mouse aim");
        std::snprintf(output->value, sizeof(output->value), "%d",
                      state->mouse_sensitivity);
        copy_text(output->default_value, "13");
        output->type = RECOMP_MOD_OPTION_CHOICE;
        output->choice_count = static_cast<int>(kSensitivityChoices.size());
        return 1;
    }
    if (index == 1) {
        copy_text(output->id, "invert-y");
        copy_text(output->label, "Invert Y axis");
        copy_text(output->description,
                  "Reverse vertical relative mouse motion.");
        copy_text(output->group, "Mouse aim");
        copy_text(output->value,
                  state->mouse_invert_y ? "true" : "false");
        copy_text(output->default_value, "false");
        output->type = RECOMP_MOD_OPTION_BOOLEAN;
        return 1;
    }
    if (index == 2) {
        copy_text(output->id, "cross-window-mouse-capture");
        copy_text(output->label, "Mouse aim on both windows");
        copy_text(output->description,
                  "Allow Prime Controls mouse aim capture to stay active "
                  "when either DS screen window is focused.");
        copy_text(output->group, "Mouse aim");
        copy_text(output->value,
                  state->cross_window_mouse_capture ? "true" : "false");
        copy_text(output->default_value, "false");
        output->type = RECOMP_MOD_OPTION_BOOLEAN;
        return 1;
    }
    if (index == 3) {
        copy_text(output->id, "virtual-stylus-sensitivity");
        copy_text(output->label, "Virtual stylus sensitivity");
        copy_text(output->description,
                  "Multiplier for mouse motion while holding virtual "
                  "stylus.");
        copy_text(output->group, "Touchscreen helpers");
        std::snprintf(output->value, sizeof(output->value), "%d",
                      state->virtual_stylus_sensitivity);
        copy_text(output->default_value, "20");
        output->type = RECOMP_MOD_OPTION_CHOICE;
        output->choice_count = static_cast<int>(kSensitivityChoices.size());
        return 1;
    }
    if (index == 4) {
        copy_text(output->id, "pad-aim-sensitivity");
        copy_text(output->label, "Pad aim sensitivity");
        copy_text(output->description,
                  "Multiplier for right-stick camera aim on a gamepad.");
        copy_text(output->group, "Gamepad");
        std::snprintf(output->value, sizeof(output->value), "%d",
                      state->pad_aim_sensitivity);
        copy_text(output->default_value, "100");
        output->type = RECOMP_MOD_OPTION_CHOICE;
        output->choice_count = static_cast<int>(kSensitivityChoices.size());
        return 1;
    }
    const bool pad_row =
        index >= 5 + static_cast<int>(kBindingOptions.size());
    if (pad_row &&
        index == 5 + static_cast<int>(kBindingOptions.size()) +
                     static_cast<int>(kPadBindingOptions.size())) {
        copy_text(output->id, "restore-gamepad-defaults");
        copy_text(output->label, "Restore gamepad defaults");
        copy_text(output->description,
                  "Reset all Prime Controls gamepad bindings and gamepad aim "
                  "sensitivity to their shipped defaults.");
        copy_text(output->group, "Gamepad");
        copy_text(output->value, "false");
        copy_text(output->default_value, "false");
        output->type = RECOMP_MOD_OPTION_BOOLEAN;
        return 1;
    }
    const BindingOption& option = pad_row
        ? kPadBindingOptions[static_cast<size_t>(
              index - 5 - static_cast<int>(kBindingOptions.size()))]
        : kBindingOptions[static_cast<size_t>(index - 5)];
    copy_text(output->id, option.id);
    copy_text(output->label, option.label);
    copy_text(output->description,
              pad_row
                  ? "Gamepad button for this Prime Controls action."
                  : "Keyboard or mouse input for this Prime Controls "
                    "action.");
    copy_text(output->group, option.group);
    copy_text(output->value, (state->action_bindings.at(option.id)).c_str());
    copy_text(output->default_value, option.default_value);
    output->type = RECOMP_MOD_OPTION_CHOICE;
    output->choice_count = static_cast<int>(
        pad_row ? kPadChoices.size() : kBindingChoices.size());
    return 1;
}

int mod_feature_choice_get(void*, const char* package_id,
                           const char* feature_id, const char* option_id,
                           int index, RecompLauncherCModChoice* output) {
    if (!package_id || !feature_id || !option_id || !output || index < 0)
        return 0;
    if (is_widescreen_feature(package_id, feature_id)) {
        if (std::strcmp(option_id, "widescreen-mode") != 0 ||
            index >= static_cast<int>(kWidescreenChoices.size())) {
            return 0;
        }
        std::memset(output, 0, sizeof(*output));
        const WidescreenChoice& choice = kWidescreenChoices[index];
        copy_text(output->value, choice.value);
        copy_text(output->label, choice.label);
        return 1;
    }
    if (std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-hd-rendering") == 0 &&
        std::strcmp(feature_id, "hd-rendering") == 0) {
        if (std::strcmp(option_id, "antialiasing") == 0) {
            if (index >= static_cast<int>(kAntialiasingChoices.size())) return 0;
            std::memset(output, 0, sizeof(*output));
            const HdChoice& choice = kAntialiasingChoices[index];
            std::snprintf(output->value, sizeof(output->value), "%d", choice.value);
            copy_text(output->label, choice.label);
            return 1;
        }
        if (std::strcmp(option_id, "internal-resolution") == 0) {
            if (index >= static_cast<int>(kInternalResolutionChoices.size()))
                return 0;
            std::memset(output, 0, sizeof(*output));
            const HdChoice& choice = kInternalResolutionChoices[index];
            std::snprintf(output->value, sizeof(output->value), "%d",
                          choice.value);
            copy_text(output->label, choice.label);
            return 1;
        }
        if (std::strcmp(option_id, "texture-upscale") == 0) {
            if (kNativeGlPreview) return 0;
            if (index >= static_cast<int>(kTextureUpscaleChoices.size()))
                return 0;
            std::memset(output, 0, sizeof(*output));
            const HdChoice& choice = kTextureUpscaleChoices[index];
            std::snprintf(output->value, sizeof(output->value), "%d",
                          choice.value);
            copy_text(output->label, choice.label);
            return 1;
        }
        return 0;
    }
    if (std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-prime-controls") != 0 ||
        std::strcmp(feature_id, "prime-controls") != 0) {
        return 0;
    }
    const bool sensitivity =
        (std::strcmp(option_id, "aim-sensitivity") == 0 ||
         std::strcmp(option_id, "virtual-stylus-sensitivity") == 0 ||
         std::strcmp(option_id, "pad-aim-sensitivity") == 0);
    if (sensitivity) {
        if (index >= static_cast<int>(kSensitivityChoices.size()))
            return 0;
        std::memset(output, 0, sizeof(*output));
        const SensitivityChoice& choice = kSensitivityChoices[index];
        std::snprintf(output->value, sizeof(output->value), "%d",
                      choice.percent);
        copy_text(output->label, choice.label);
        return 1;
    }
    if (std::strcmp(option_id, "invert-y") == 0 ||
        std::strcmp(option_id, "cross-window-mouse-capture") == 0 ||
        std::strcmp(option_id, "restore-gamepad-defaults") == 0) {
        return 0;
    }
    for (const BindingOption& option : kPadBindingOptions) {
        if (std::strcmp(option_id, option.id) != 0) continue;
        if (index >= static_cast<int>(kPadChoices.size())) return 0;
        std::memset(output, 0, sizeof(*output));
        const BindingChoice& choice = kPadChoices[index];
        copy_text(output->value, choice.value);
        copy_text(output->label, choice.label);
        return 1;
    }
    if (index >= static_cast<int>(kBindingChoices.size())) {
        return 0;
    }
    bool known_option = false;
    for (const BindingOption& option : kBindingOptions) {
        if (std::strcmp(option_id, option.id) == 0) known_option = true;
    }
    if (!known_option) return 0;
    std::memset(output, 0, sizeof(*output));
    const BindingChoice& choice = kBindingChoices[index];
    copy_text(output->value, choice.value);
    copy_text(output->label, choice.label);
    return 1;
}

int mod_feature_set_option(void* context, const char* package_id,
                           const char* feature_id, const char* option_id,
                           const char* value) {
    if (!context || !package_id || !feature_id || !option_id || !value)
        return 0;
    if (is_widescreen_feature(package_id, feature_id)) {
        if (std::strcmp(option_id, "widescreen-mode") != 0 ||
            !is_widescreen_choice(value)) {
            return 0;
        }
        auto* state = static_cast<ModState*>(context);
        state->widescreen_mode = value;
        return 1;
    }
    auto* hd_state = static_cast<ModState*>(context);
    if (std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-hd-rendering") == 0 &&
        std::strcmp(feature_id, "hd-rendering") == 0) {
        char* hd_end = nullptr;
        const long hd_parsed = std::strtol(value, &hd_end, 10);
        if (!hd_end || hd_end == value || *hd_end != 0) return 0;
        if (std::strcmp(option_id, "antialiasing") == 0) {
            for (const HdChoice& choice : kAntialiasingChoices) {
                if (choice.value != hd_parsed) continue;
                hd_state->hd_antialiasing = static_cast<int>(hd_parsed);
                if (hd_parsed && hd_state->internal_resolution < 2)
                    hd_state->internal_resolution = 2;
                return 1;
            }
            return 0;
        }
        if (std::strcmp(option_id, "internal-resolution") == 0) {
            for (const HdChoice& choice : kInternalResolutionChoices) {
                if (choice.value != hd_parsed) continue;
                hd_state->internal_resolution = static_cast<int>(hd_parsed);
                if (hd_parsed == 1) hd_state->hd_antialiasing = 0;
                return 1;
            }
            return 0;
        }
        if (std::strcmp(option_id, "texture-upscale") == 0) {
            if (kNativeGlPreview) return 0;
            for (const HdChoice& choice : kTextureUpscaleChoices) {
                if (choice.value != hd_parsed) continue;
                hd_state->texture_upscale = static_cast<int>(hd_parsed);
                return 1;
            }
            return 0;
        }
        return 0;
    }
    if (std::strcmp(package_id, NDS_TITLE_MOD_PREFIX "-prime-controls") != 0 ||
        std::strcmp(feature_id, "prime-controls") != 0) {
        return 0;
    }
    auto* state = static_cast<ModState*>(context);
    if (std::strcmp(option_id, "aim-sensitivity") == 0 ||
        std::strcmp(option_id, "virtual-stylus-sensitivity") == 0 ||
        std::strcmp(option_id, "pad-aim-sensitivity") == 0) {
        char* end = nullptr;
        const long parsed = std::strtol(value, &end, 10);
        if (!end || *end != '\0' || parsed < 10 || parsed > 400)
            return 0;
        if (std::strcmp(option_id, "aim-sensitivity") == 0)
            state->mouse_sensitivity = static_cast<int>(parsed);
        else if (std::strcmp(option_id, "virtual-stylus-sensitivity") == 0)
            state->virtual_stylus_sensitivity = static_cast<int>(parsed);
        else
            state->pad_aim_sensitivity = static_cast<int>(parsed);
        return 1;
    }
    if (std::strcmp(option_id, "invert-y") == 0) {
        if (std::strcmp(value, "true") == 0) state->mouse_invert_y = true;
        else if (std::strcmp(value, "false") == 0)
            state->mouse_invert_y = false;
        else return 0;
        return 1;
    }
    if (std::strcmp(option_id, "cross-window-mouse-capture") == 0) {
        if (std::strcmp(value, "true") == 0)
            state->cross_window_mouse_capture = true;
        else if (std::strcmp(value, "false") == 0)
            state->cross_window_mouse_capture = false;
        else return 0;
        return 1;
    }
    if (std::strcmp(option_id, "restore-gamepad-defaults") == 0) {
        if (std::strcmp(value, "false") == 0) return 1;
        if (std::strcmp(value, "true") != 0) return 0;
        reset_prime_gamepad_defaults(state);
        return 1;
    }
    for (const BindingOption& option : kPadBindingOptions) {
        if (std::strcmp(option_id, option.id) != 0) continue;
        for (const BindingChoice& choice : kPadChoices) {
            if (std::strcmp(choice.value, value) == 0) {
                state->action_bindings.at(option.id) = value;
                return 1;
            }
        }
        return 0;
    }
    if (!is_binding_choice(value)) return 0;
    for (const BindingOption& option : kBindingOptions) {
        if (std::strcmp(option_id, option.id) == 0) {
            state->action_bindings.at(option.id) = value;
            return 1;
        }
    }
    return 0;
}

int mod_commit(void* context, const char* image) {
    if(!context)return 0;
    auto& state=*static_cast<ModState*>(context);
    if(NDS_TITLE_FIRMWARE && image && *image) {
        if(!ensure_firmware_catalog(state,image))return 0;
        state.rom_path=image;
    }
    if(!save_mod_state(state))return 0;
    if(!image||!*image)return 1;
    if(!rmod_commit(state.catalog,image)){state.last_error=rmod_error(state.catalog);return 0;}
    return 1;
}

int mod_install(void* context,const char* archive) {
    auto& state=*static_cast<ModState*>(context);
    const int ok=rmod_install(state.catalog,archive);
    if(!ok)state.last_error=rmod_error(state.catalog);
    return ok;
}

int mod_enable_with_catalog(void* context,const char* package,const char* feature,int enabled) {
    if(mod_feature_enable(context,package,feature,enabled))return 1;
    auto& state=*static_cast<ModState*>(context);
    const int ok=rmod_enable(state.catalog,package,feature,enabled);
    if(!ok)state.last_error=rmod_error(state.catalog);
    return ok;
}

#if defined(RMOD_CATALOG_QUERY_API)
int catalog_option_get(void* context,const char* p,const char* f,int index,RecompLauncherCModOption* out) {
    if(mod_feature_option_get(context,p,f,index,out))return 1;
    if(!context||!out||index<0)return 0;
    rmod_option_info o{};auto& state=*static_cast<ModState*>(context);
    if(!rmod_option_at(state.catalog,p,f,static_cast<size_t>(index),&o))return 0;
    std::memset(out,0,sizeof(*out));copy_text(out->id,o.id);copy_text(out->label,o.label);
    copy_text(out->description,o.description);copy_text(out->group,o.group);
    copy_text(out->value,o.value);copy_text(out->default_value,o.default_value);
    out->type=o.type==RMOD_OPTION_BOOLEAN?RECOMP_MOD_OPTION_BOOLEAN:
        o.type==RMOD_OPTION_CHOICE?RECOMP_MOD_OPTION_CHOICE:RECOMP_MOD_OPTION_INTEGER;
    out->min_value=o.min_value;out->max_value=o.max_value;out->step=o.step;
    out->choice_count=static_cast<int>(o.choice_count);return 1;
}
int catalog_choice_get(void* context,const char* p,const char* f,const char* option,int index,RecompLauncherCModChoice* out) {
    if(mod_feature_choice_get(context,p,f,option,index,out))return 1;
    if(!context||!out||index<0)return 0;
    rmod_choice_info c{};auto& state=*static_cast<ModState*>(context);
    if(!rmod_choice_at(state.catalog,p,f,option,static_cast<size_t>(index),&c))return 0;
    std::memset(out,0,sizeof(*out));copy_text(out->value,c.value);copy_text(out->label,c.label);return 1;
}
int catalog_set_option(void* context,const char* p,const char* f,const char* option,const char* value) {
    if(mod_feature_set_option(context,p,f,option,value))return 1;
    auto& state=*static_cast<ModState*>(context);
    const int ok=rmod_option_set(state.catalog,p,f,option,value);
    if(!ok)state.last_error=rmod_error(state.catalog);return ok;
}
int catalog_resource_count(void* context,const char* p,const char* f) {
    rmod_feature_details d{};auto& state=*static_cast<ModState*>(context);
    return rmod_feature_details_get(state.catalog,p,f,&d)?static_cast<int>(d.resource_count):0;
}
int catalog_resource_get(void* context,const char* p,const char* f,int index,RecompLauncherCModResource* out) {
    if(!context||!out||index<0)return 0;
    rmod_resource_info r{};auto& state=*static_cast<ModState*>(context);
    if(!rmod_resource_at(state.catalog,p,f,static_cast<size_t>(index),&r))return 0;
    std::memset(out,0,sizeof(*out));copy_text(out->id,r.id);copy_text(out->label,r.label);
    copy_text(out->description,r.description);copy_text(out->format,r.format[0]?r.format:"file");
    copy_text(out->path,r.selected_path);copy_text(out->file_patterns,r.file_patterns);
    copy_text(out->file_description,r.file_description);out->required=r.required;
    bool enabled=false;
    for(size_t n=0;n<rmod_feature_count(state.catalog);++n) {
        rmod_feature_info feature{};
        if(rmod_feature_at(state.catalog,n,&feature) && !std::strcmp(feature.package_id,p) &&
           !std::strcmp(feature.feature_id,f)) {enabled=feature.enabled!=0;break;}
    }
    out->verified=enabled && out->path[0];
    copy_text(out->status,out->path[0]?(enabled?"Selected":"Selected; checked when enabled"):
        (r.required?"Required: select a file":"Not selected"));
    const std::string resource=std::string("resource:")+r.id;
    for(size_t n=0;n<rmod_diagnostic_count(state.catalog);++n) {
        rmod_diagnostic_info d{};
        if(rmod_diagnostic_at(state.catalog,n,&d) && !std::strcmp(d.package_id,p) &&
           !std::strcmp(d.feature_id,f)) {
            // A target/dependency error can stop core validation before it
            // reaches this resource. Do not infer a successful file check.
            out->verified=0;
            if(resource==d.resource) {copy_text(out->status,d.message);break;}
            copy_text(out->status,"Resolve this feature's validation errors");
        }
    }
    return 1;
}
int catalog_resource_set(void* context,const char* p,const char* f,const char* id,const char* path) {
    if(!context||!p||!f)return 0;
    auto& state=*static_cast<ModState*>(context);int enabled=0;
    for(size_t n=0;n<rmod_feature_count(state.catalog);++n) {
        rmod_feature_info feature{};
        if(rmod_feature_at(state.catalog,n,&feature) && !std::strcmp(feature.package_id,p) &&
           !std::strcmp(feature.feature_id,f)) {enabled=feature.enabled;break;}
    }
    // The pinned core refreshes resource diagnostics when the feature's
    // selection is applied. Reapply its existing enabled value after a path
    // change, with all hashing/validation owned by the shared provider.
    const int ok=rmod_resource_set(state.catalog,p,f,id,path) && rmod_enable(state.catalog,p,f,enabled);
    if(!ok)state.last_error=rmod_error(state.catalog);return ok;
}
int catalog_diagnostic_count(void* context,const char* p,const char* f) {
    if(!context||!p||!f)return 0;
    auto& state=*static_cast<ModState*>(context);int count=0;
    for(size_t n=0;n<rmod_diagnostic_count(state.catalog);++n) {
        rmod_diagnostic_info d{};
        if(rmod_diagnostic_at(state.catalog,n,&d) && !std::strcmp(d.package_id,p) &&
           !std::strcmp(d.feature_id,f))++count;
    }
    return count;
}
int catalog_diagnostic_get(void* context,const char* p,const char* f,int index,RecompLauncherCModDiagnostic* out) {
    if(!context||!p||!f||index<0||!out)return 0;
    auto& state=*static_cast<ModState*>(context);
    for(size_t n=0;n<rmod_diagnostic_count(state.catalog);++n) {
        rmod_diagnostic_info d{};
        if(!rmod_diagnostic_at(state.catalog,n,&d) || std::strcmp(d.package_id,p) ||
           std::strcmp(d.feature_id,f) || index--!=0)continue;
        std::memset(out,0,sizeof(*out));out->severity=RECOMP_MOD_DIAGNOSTIC_ERROR;
        copy_text(out->resource,d.resource);copy_text(out->message,d.message);
        copy_text(out->related_package_id,d.related_package_id);
        copy_text(out->related_feature_id,d.related_feature_id);return 1;
    }
    return 0;
}
#endif

const char* mod_last_error(void* context) {
    return context ? static_cast<ModState*>(context)->last_error.c_str() : "";
}

RecompLauncherCModProvider make_mod_provider(ModState* state) {
    RecompLauncherCModProvider provider{};
    provider.ctx = state;
    provider.commit = mod_commit;
    provider.commit_netplay = mod_commit;
    provider.install_archive = mod_install;
    provider.last_error = mod_last_error;
    provider.feature_count = mod_feature_count;
    provider.feature_get = mod_feature_get;
    provider.feature_option_get = mod_feature_option_get;
    provider.feature_choice_get = mod_feature_choice_get;
    provider.feature_enable = mod_enable_with_catalog;
    provider.feature_set_option = mod_feature_set_option;
#if defined(RMOD_CATALOG_QUERY_API)
    provider.feature_option_get=catalog_option_get;provider.feature_choice_get=catalog_choice_get;
    provider.feature_set_option=catalog_set_option;provider.feature_resource_count=catalog_resource_count;
    provider.feature_resource_get=catalog_resource_get;provider.feature_resource_set_path=catalog_resource_set;
    provider.diagnostic_count=catalog_diagnostic_count;provider.diagnostic_get=catalog_diagnostic_get;
#endif
    provider.archive_extension = ".ndsmod";
    provider.archive_description = "Nintendo DS mod package";
    return provider;
}

// â”€â”€ BIOS handling, psxrecomp-style â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// The persisted BIOS setting names any ONE of the three retail dump files;
// its folder is what the runner receives. Empty = built-in FreeBIOS +
// generated firmware. No startup prompts: the choice lives in settings and
// the first-run wizard's BIOS row, and bios_verify explains each state.

struct NdsDump {
    const char* file;
    size_t size;
    const char* sha1;
};
void show_launch_error(const char* message);

constexpr std::array<NdsDump, 3> kNdsDumps{{
    {"biosnds9.rom", 4096, "bfaac75f101c135e32e2aaf541de6b1be4c8c62d"},
    {"biosnds7.rom", 16384, "24f67bdea115a2c847c8813a262502ee1607b7df"},
    {"firmware.bin", 262144, "ae22de59fbf3f35ccfbeacaeba6fa87ac5e7b14b"},
}};

std::filesystem::path bios_dir_from_setting(const char* setting) {
    if (!setting || !setting[0]) return {};
    std::error_code error;
    const std::filesystem::path picked(setting);
    if (std::filesystem::is_directory(picked, error)) return picked;
    return picked.parent_path();
}

// 0 = dump missing, 1 = verified, 2 = present but wrong size/hash.
int check_dump_file(const std::filesystem::path& path, const NdsDump& dump) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) return 0;
    const std::streamoff size = file.tellg();
    if (size != static_cast<std::streamoff>(dump.size)) return 2;
    std::vector<uint8_t> data(dump.size);
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(data.data()),
                   static_cast<std::streamsize>(data.size()))) {
        return 2;
    }
    return gba::sha1(data.data(), data.size()).hex() == dump.sha1 ? 1 : 2;
}

int check_dump(const std::filesystem::path& dir, const NdsDump& dump) {
    return check_dump_file(dir / dump.file, dump);
}

bool firmware_image_valid(const std::filesystem::path& path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    return !error && (size == 0x20000 || size == 0x40000);
}

int read_firmware(void*, const char* path, uint8_t** bytes, size_t* size,
                  char* error, size_t error_size) {
    if (!firmware_image_valid(std::filesystem::u8path(path))) {
        std::snprintf(error, error_size, "Choose an original 128 or 256 KiB Nintendo DS firmware dump.");
        return 0;
    }
    std::ifstream input(std::filesystem::u8path(path), std::ios::binary | std::ios::ate);
    const auto length = input.tellg();
    if (length != 0x20000 && length != 0x40000) return 0;
    *size = static_cast<size_t>(length);
    *bytes = static_cast<uint8_t*>(std::malloc(*size));
    if (!*bytes) return 0;
    input.seekg(0);
    if (input.read(reinterpret_cast<char*>(*bytes), static_cast<std::streamsize>(*size))) return 1;
    std::free(*bytes); *bytes = nullptr; *size = 0;
    std::snprintf(error, error_size, "Could not read the selected firmware dump.");
    return 0;
}

bool select_firmware_bios(const std::filesystem::path& firmware,
                          std::string& remembered, const NdsDump& dump) {
    const auto nearby = firmware.parent_path() / dump.file;
    if (check_dump_file(nearby, dump) == 1) {
        const auto utf8 = nearby.u8string();
        remembered.assign(utf8.begin(), utf8.end());
        return true;
    }
    if (check_dump_file(std::filesystem::u8path(remembered), dump) == 1) return true;
    // Unattended callers supply all original paths; never open a native
    // picker on the owner's desktop from a hidden validation/training run.
    if (const char* hidden = std::getenv("LNG_TEST_HIDDEN"); hidden && !std::strcmp(hidden, "1")) {
        std::fprintf(stderr, "Missing original firmware boot input: %s\n", dump.file);
        return false;
    }
    const char* patterns[] = {"*.rom", "*.bin"};
    char selected[2048]{};
    const std::string label = std::string("Select original Nintendo DS ") +
        (dump.size == 16384 ? "ARM7 BIOS" : "ARM9 BIOS");
    if (!launcher_pick_file(label.c_str(), patterns, 2, "Nintendo DS BIOS", selected, sizeof(selected))) return false;
    if (check_dump_file(std::filesystem::u8path(selected), dump) != 1) {
        show_launch_error("The selected file is not a supported original Nintendo DS BIOS.");
        return false;
    }
    remembered = selected;
    return true;
}

// 0 = rom missing, 1 = verified, 2 = present but wrong hash.
int check_rom(const std::filesystem::path& path, const char* expected_sha1) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) return 0;
    const std::streamoff size = file.tellg();
    if (size <= 0) return 2;
    std::vector<uint8_t> data(static_cast<std::size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(data.data()),
                   static_cast<std::streamsize>(data.size()))) {
        return 2;
    }
    return gba::sha1(data.data(), data.size()).hex() == expected_sha1 ? 1 : 2;
}

int nds_bios_verify(const char* bios_path, RecompLauncherCBiosVerify* out) {
    if (!out) return 0;
    std::memset(out, 0, sizeof(*out));
    if (!bios_path || !bios_path[0]) {
        // Empty = the no-dump default; always launchable, like OpenBIOS.
        out->ok = 1;
        std::snprintf(out->detail, sizeof(out->detail),
                      "Using built-in FreeBIOS + generated firmware "
                      "(no dumps required).");
        return 1;
    }
    try {
        const std::filesystem::path dir = bios_dir_from_setting(bios_path);
        int missing = 0, mismatched = 0;
        for (const NdsDump& dump : kNdsDumps) {
            const int state = check_dump(dir, dump);
            if (state == 0) ++missing;
            if (state == 2) ++mismatched;
        }
        if (missing == 0 && mismatched == 0) {
            out->ok = 1;
            std::snprintf(out->detail, sizeof(out->detail),
                          "Retail BIOS + firmware dumps verified (SHA-1 ok).");
            return 1;
        }
        if (missing > 0) {
            std::snprintf(out->detail, sizeof(out->detail),
                          "Folder must contain biosnds9.rom, biosnds7.rom "
                          "and firmware.bin (%d missing). Clear the "
                          "selection to use FreeBIOS.", missing);
            return 1;
        }
        out->warn = 1;
        std::snprintf(out->detail, sizeof(out->detail),
                      "%d dump(s) fail SHA-1 verification; the game will "
                      "refuse to start. Clear the selection to use FreeBIOS.",
                      mismatched);
        return 1;
    } catch (...) {
        std::snprintf(out->detail, sizeof(out->detail),
                      "Could not read the selected BIOS folder.");
        return 1;
    }
}

bool ensure_firmware_catalog(ModState& state, const char* image) {
    if(!NDS_TITLE_FIRMWARE || !image || !*image)return true;
    std::ifstream input(std::filesystem::u8path(image),std::ios::binary|std::ios::ate);
    const auto length=input.tellg();
    if(length!=0x20000 && length!=0x40000) {
        state.last_error="Choose an original 128 or 256 KiB Nintendo DS firmware dump.";
        return false;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(length));
    input.seekg(0);std::array<uint8_t,32> digest{};
    if(!input.read(reinterpret_cast<char*>(bytes.data()),static_cast<std::streamsize>(bytes.size())) ||
       !rmod_sha256_bytes(bytes.data(),bytes.size(),digest.data())) {
        state.last_error="Could not read the selected firmware.";return false;
    }
    constexpr char hex[]="0123456789abcdef";
    std::string target;
    for(uint8_t byte:digest){target+=hex[byte>>4];target+=hex[byte&15];}
    if(state.catalog && target==state.catalog_image_sha256)return true;
    auto* next=rmod_create();
    const auto root=state.settings_path.parent_path()/"mods";
    if(!next || !rmod_register_plugin(next,"nds.memory-plan","",+[]{}) ||
#if defined(NDS_ENABLE_VISUAL_REMIX)
       // Name only: the runner owns the adapter. See docs/VISUAL_REMIX.md.
       !rmod_register_plugin(next,"ndsrecomp.visual_remix","",+[]{}) ||
#endif
       !rmod_initialize(next,root.string().c_str(),NDS_TITLE_GAME_ID,target.c_str())) {
        state.last_error=rmod_error(next);if(next)rmod_destroy(next);return false;
    }
    if(state.catalog)rmod_destroy(state.catalog);
    state.catalog=next;state.catalog_image_sha256=target;return true;
}

int nds_persist_setup(void* context, const char* rom_path,
                      const char* bios_path) {
    if (!context) return 1;
    auto* state = static_cast<ModState*>(context);
    // beads-lqa.3: the ROM path used to be discarded here, which is why the
    // pick never survived a relaunch. An empty callback value means "no ROM
    // selected right now", not "forget the remembered one" -- the launcher
    // fires this on BIOS browse too, and clearing on those would resurrect the
    // original bug.
    if(NDS_TITLE_FIRMWARE && rom_path && *rom_path && !ensure_firmware_catalog(*state,rom_path))return 1;
    if (rom_path && rom_path[0]) state->rom_path = rom_path;
    state->bios_path = bios_path ? bios_path : "";
    return save_mod_state(*state) ? 0 : 1;
}

#ifdef _WIN32

std::wstring widen(const char* source) {
    if (!source || !source[0]) return {};
    const int count = MultiByteToWideChar(
        CP_UTF8, 0, source, -1, nullptr, 0);
    if (count <= 1) return {};
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, source, -1, result.data(), count);
    result.resize(static_cast<size_t>(count - 1));
    return result;
}

std::wstring quote(const std::wstring& value) {
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t ch : value) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(ch);
            backslashes = 0;
            continue;
        }
        out.append(backslashes, L'\\');
        backslashes = 0;
        out.push_back(ch);
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

void append_arg(std::wstring& command, const wchar_t* name,
                const std::wstring& value) {
    command += L" ";
    command += name;
    command += L" ";
    command += quote(value);
}

void append_savestate_dir_arg(std::wstring& command,
                              const std::filesystem::path& data_dir) {
    append_arg(command, L"--savestate-dir",
               (data_dir / "savestates").wstring());
}

void append_binding_args(std::wstring& command, const ModState& mods) {
    append_arg(command, L"--keyboard-bindings", widen(nds_format_bindings(mods.keyboard_bindings).c_str()));
    append_arg(command, L"--gamepad-bindings", widen(nds_format_bindings(mods.gamepad_bindings).c_str()));
    for (const BindingOption& option : kBindingOptions) {
        std::wstring flag = L"--mph-bind-";
        flag += widen(option.id);
        append_arg(command, flag.c_str(),
                   widen((mods.action_bindings.at(option.id)).c_str()));
    }
    for (const BindingOption& option : kPadBindingOptions) {
        // Row id "pad-<action>" maps to --mph-pad-bind-<action>.
        std::wstring flag = L"--mph-pad-bind-";
        flag += widen(option.id + std::strlen("pad-"));
        append_arg(command, flag.c_str(),
                   widen((mods.action_bindings.at(option.id)).c_str()));
    }
}

// The normal player loads packaged compiled shards without source tools.
// Compiler environment variables and leftover developer toolchains never
// enable compilation here. Keep the existing activation delay unchanged.
void append_live_overlay_args(std::wstring& command,
                              const std::filesystem::path& game_dir) {
    std::error_code error;
    const auto cache=game_dir/"live-shard-cache";
    if (!std::filesystem::is_regular_file(cache/"live-index.json",error) ||
        !std::filesystem::is_regular_file(cache/"shard-manifest.json",error)) return;
    command += L" --live-overlay-enable";
    append_arg(command, L"--live-overlay-activation-delay-ms", L"90000");
    append_arg(command, L"--live-overlay-cache", cache.wstring());
}

#else

void append_arg(std::vector<std::string>& args, const std::string& name,
                const std::string& value) {
    args.push_back(name);
    args.push_back(value);
}

void append_savestate_dir_arg(std::vector<std::string>& args,
                              const std::filesystem::path& data_dir) {
    append_arg(args, "--savestate-dir",
               (data_dir / "savestates").string());
}

void append_binding_args(std::vector<std::string>& args,
                         const ModState& mods) {
    append_arg(args, "--keyboard-bindings", nds_format_bindings(mods.keyboard_bindings));
    append_arg(args, "--gamepad-bindings", nds_format_bindings(mods.gamepad_bindings));
    for (const BindingOption& option : kBindingOptions) {
        append_arg(args, std::string("--mph-bind-") + option.id,
                   mods.action_bindings.at(option.id));
    }
    for (const BindingOption& option : kPadBindingOptions) {
        append_arg(args,
                   std::string("--mph-pad-bind-") +
                       (option.id + std::strlen("pad-")),
                   mods.action_bindings.at(option.id));
    }
}

void append_live_overlay_args(std::vector<std::string>& args,
                              const std::filesystem::path& game_dir) {
    std::error_code error;
    const auto cache=game_dir/"live-shard-cache";
    if (!std::filesystem::is_regular_file(cache/"live-index.json",error) ||
        !std::filesystem::is_regular_file(cache/"shard-manifest.json",error)) return;
    args.push_back("--live-overlay-enable");
    append_arg(args, "--live-overlay-activation-delay-ms", "90000");
    append_arg(args, "--live-overlay-cache", cache.string());
}

#endif

void show_launch_error(const char* message) {
#ifdef _WIN32
    MessageBoxW(nullptr, widen(message).c_str(),
                NDS_TITLE_WNAME, MB_OK | MB_ICONERROR);
#else
    auto try_dialog = [](const char* program,
                         std::initializer_list<const char*> args) {
        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        argv.push_back(const_cast<char*>(program));
        for (const char* arg : args)
            argv.push_back(const_cast<char*>(arg));
        argv.push_back(nullptr);

        pid_t pid = 0;
        if (posix_spawnp(&pid, program, nullptr, nullptr, argv.data(),
                         environ) != 0) {
            return false;
        }
        int status = 0;
        waitpid(pid, &status, 0);
        return true;
    };

    if (try_dialog("zenity", {"--error", "--text", message}) ||
        try_dialog("kdialog", {"--error", message}) ||
        try_dialog("xmessage", {message})) {
        return;
    }
    std::fprintf(stderr, "%s\n", message);
#endif
}

const char* runner_screen_layout_arg(int display_layout) {
    return nds_launcher_screen_layout_arg(display_layout);
}

const char* runner_fullscreen_arg(int fullscreen) {
    switch (fullscreen) {
        case 1: return "borderless";
        case 2: return "exclusive";
        default: return "off";
    }
}

bool launch_runner(const std::filesystem::path& game_dir, const char* rom,
                   int display_layout, int fullscreen, bool adaptive,
                   const ModState& mods,
                   int supersampling, int antialiasing,
                   const char* expected_sha1) {
    if (!rom || !rom[0]) {
        show_launch_error(
            "Select the original game cartridge to play.");
        return false;
    }

    const int rom_status = NDS_TITLE_FIRMWARE
        ? (firmware_image_valid(std::filesystem::u8path(rom)) ? 1 : 2)
        : check_rom(std::filesystem::u8path(rom), expected_sha1);
    if (rom_status == 0) {
        show_launch_error(
            "The selected ROM could not be found or opened.\n\n"
            "Please verify that the file exists.");
        return false;
    }
    if (rom_status == 2) {
        show_launch_error(
            NDS_TITLE_FIRMWARE ? "Choose an original 128 or 256 KiB Nintendo DS firmware dump." :
            "The selected cartridge does not match a supported original edition.");
        return false;
    }

    std::filesystem::path data_dir = game_dir;
#ifndef _WIN32
    if (const char* env = std::getenv("NDS_DATA_DIR");
        env && env[0])
        data_dir = std::filesystem::absolute(env);
#endif

    const RunnerLaunchProfile profile = runner_launch_profile(mods);
    const bool fit_single = mods.single_screen && mods.adaptive_widescreen && !runner_widescreen_width_arg(mods);
    const bool blend = !mods.single_screen && mods.frame_interpolation && (!NDS_TITLE_STACKED_BLEND || display_layout == 0);
    std::string review_port;
    if(const char* review=std::getenv("NDS_OWNER_REVIEW");review && !std::strcmp(review,"1")) {
        if(const char* requested=std::getenv("NDS_OWNER_REVIEW_PORT");requested && *requested) {
            char* end=nullptr;const unsigned long port=std::strtoul(requested,&end,10);
            if(!end || *end || port==0 || port>65535) {
                show_launch_error("The review connection port is invalid.");return false;
            }
            review_port=std::to_string(port);
        }
    }
    const std::filesystem::path runner = game_dir / profile.runner;
    const std::filesystem::path config = game_dir / "game.toml";

    if (const char* error = runner_files_error(game_dir)) {
#ifdef _WIN32
        MessageBoxW(nullptr, widen(error).c_str(),
            NDS_TITLE_WNAME, MB_OK | MB_ICONERROR);
#else
        std::fprintf(stderr, "%s\n", error);
#endif
        return false;
    }

    // BIOS selection is a persisted setting (psxrecomp model), never a
    // launch-time prompt. A configured folder means the retail dumps; an
    // empty setting means the built-in FreeBIOS + generated firmware â€”
    // unless the release's own bios folder already holds all three dumps
    // (the pre-settings convention), which keeps existing installs on the
    // faithful path without reconfiguration.
    std::filesystem::path bios = bios_dir_from_setting(
        mods.bios_path.c_str());
    bool no_dumps_mode = false;
    if (bios.empty()) {
        bios = data_dir / "bios";
        bool conventional_dumps = true;
        for (const NdsDump& dump : kNdsDumps) {
            if (!std::filesystem::is_regular_file(bios / dump.file))
                conventional_dumps = false;
        }
        if (!conventional_dumps) {
            no_dumps_mode = true;
            // The bios folder still hosts the persisted per-install identity.
            std::error_code error;
            std::filesystem::create_directories(bios, error);
        }
    }

    if (NDS_TITLE_FIRMWARE) no_dumps_mode = false;
    const std::filesystem::path firmware_state = NDS_TITLE_FIRMWARE && NDS_TITLE_FIRMWARE_STATE[0]
        ? data_dir / NDS_TITLE_FIRMWARE_STATE
        : firmware_state_path(mods.settings_path, no_dumps_mode);
    const std::filesystem::path diagnostics_dir =
        diagnostics_dir_path(data_dir);
    // Some existing titles placed battery saves beside their old launcher.
    // Keep using that declared location; never copy over a player's save.
    const std::filesystem::path save_path = NDS_TITLE_SAVE_PATH[0]
        ? data_dir / NDS_TITLE_SAVE_PATH : std::filesystem::path{};
    if (!save_path.empty()) {
        std::error_code error;
        std::filesystem::create_directories(save_path.parent_path(), error);
        if (error) {
            show_launch_error("Could not open the game's save directory.");
            return false;
        }
    }

#ifdef _WIN32
    const std::wstring rom_wide = widen(rom);
    if (rom_wide.empty()) return false;
    std::wstring widescreen_width_arg;
    if (const int width = runner_widescreen_width_arg(mods); width > 0) {
        widescreen_width_arg =
            L" --widescreen-width " + std::to_wstring(width);
    }

    std::wstring command =
        quote(runner.wstring()) + L" " + quote(bios.wstring()) +
        (NDS_TITLE_FIRMWARE ? L" --interactive --firmware-path " : L" --interactive --rom ") + quote(rom_wide) +
        L" --config " + quote(config.wstring()) +
        L" --screen-layout " + widen(mods.single_screen ? "pip" : runner_screen_layout_arg(display_layout)) +
        (mods.single_screen ? (fit_single ? L" --single-screen fit --widescreen-width 684" : L" --single-screen fixed") : L"") +
        L" --fullscreen " + widen(runner_fullscreen_arg(fullscreen)) +
        L" --adaptive-widescreen " +
        (adaptive && NDS_TITLE_WIDESCREEN ? NDS_TITLE_WADAPTIVE : L"none") +
        widescreen_width_arg +
        // Inert unless the HD mod is on, so the faithful native output stays
        // the default for anyone who never opens the Mods page.
        L" --internal-resolution " +
        std::to_wstring(mods.hd_rendering ? mods.internal_resolution : 1) +
        L" --texture-upscale " +
        std::to_wstring(!kNativeGlPreview && mods.hd_rendering ? mods.texture_upscale : 1) +
        // Explicit both ways: a player who never opens the Mods page gets
        // the untouched 60 Hz frame train, not whatever a stale game.toml
        // or environment variable happens to say.
        L" --frame-interpolation " +
        (blend ? L"blend" : L"off") +
        L" --supersampling " + std::to_wstring(supersampling) +
        L" --antialiasing " + std::to_wstring((std::max)(antialiasing,
            mods.hd_rendering ? mods.hd_antialiasing : 0)) +
        L" --relative-mouse-touch " +
        (mods.prime_controls ? L"on" : L"off") +
        L" --relative-mouse-sensitivity " +
        std::to_wstring(mods.mouse_sensitivity) +
        L" --relative-mouse-invert-y " +
        (mods.mouse_invert_y ? L"on" : L"off") +
        L" --relative-mouse-fire-key l" +
        L" --mph-prime-controls " +
        (mods.prime_controls ? L"on" : L"off") +
        L" --mph-prime-unified-window-focus " +
        (mods.cross_window_mouse_capture ? L"on" : L"off") +
        L" --mph-virtual-stylus-sensitivity " +
        std::to_wstring(mods.virtual_stylus_sensitivity) +
        L" --mph-pad-aim-sensitivity " +
        std::to_wstring(mods.pad_aim_sensitivity) +
        // Authentic firmware LLE is still available to framework tests, but
        // it can spend an unbounded interval before display timing starts and
        // presents two white windows to a player. Direct cartridge boot uses
        // the same mutable firmware image (identity, WFC settings, updates)
        // while entering the title deterministically.
        (NDS_TITLE_FIRMWARE ? L" --startup-mode automatic --boot firmware" :
                             L" --startup-mode automatic --boot direct");
    if (NDS_TITLE_FIRMWARE) {
        append_arg(command, L"--bios7-path", widen(mods.bios7_path.c_str()));
        append_arg(command, L"--bios9-path", widen(mods.bios9_path.c_str()));
    }

    append_arg(command, L"--network", widen(profile.network));
    if(!review_port.empty())append_arg(command,L"--port",widen(review_port.c_str()));
    append_arg(command, L"--wfc", widen(profile.wfc));
    append_arg(command, L"--wfc-provider", widen(profile.wfc_provider));

    append_arg(command, L"--firmware-state-path", firmware_state.wstring());
    if (!save_path.empty()) append_arg(command,L"--save-path",save_path.wstring());
    append_arg(command, L"--pip-corner", widen(title_pip_corner_arg(display_layout)));
    append_arg(command, L"--pip-main-screen", widen(nds_launcher_pip_main_arg(display_layout,kPipCapabilities)));
    append_arg(command, L"--execution-model", widen(profile.execution_model));
    append_arg(command, L"--diagnostics",
               mods.diagnostics ? L"on" : L"off");
    append_arg(command, L"--diagnostics-dir", diagnostics_dir.wstring());
    for(const auto& [name,value]:stylus_launch_args(mods))
        append_arg(command,widen(name.c_str()).c_str(),widen(value.c_str()));
    append_arg(command, L"--runtime-settings-path",
               mods.settings_path.wstring());
    append_savestate_dir_arg(command, data_dir);
    // beads-yjp.16: the firmware console nickname. Passed only when the
    // player both configured a name and left the identity feature on;
    // otherwise the runner leaves the firmware's own name alone (a retail
    // dump keeps its console's real nickname, a generated image keeps
    // "ndsrecomp"). Re-validated here so a hand-edited mods.ini can never
    // hand the runner a name it will refuse to start on.
    if (!NDS_TITLE_FIRMWARE && valid_player_name(mods.player_name))
        append_arg(command, L"--player-name",
                   widen(mods.player_name.c_str()));
    if (no_dumps_mode)
        command += L" --freebios --generated-firmware";
    append_binding_args(command, mods);
    append_live_overlay_args(command, game_dir);

    ScopedRendererEnv renderer_env(runner_renderer_policy_arg(mods));
    // Keep the normal child launch's startup/exit diagnostics available even
    // though the launcher closes and the game has no console window.
    std::error_code log_error;
    std::filesystem::create_directories(diagnostics_dir,log_error);
    const auto log_path=diagnostics_dir/(
        "runner-"+std::to_string(GetCurrentProcessId())+"-"+
        std::to_string(GetTickCount64())+".log");
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES),nullptr,TRUE};
    HANDLE log=CreateFileW(log_path.c_str(),GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,
                          &security,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    if(log!=INVALID_HANDLE_VALUE) {
        startup.dwFlags|=STARTF_USESTDHANDLES;
        startup.hStdOutput=log;startup.hStdError=log;
        startup.hStdInput=GetStdHandle(STD_INPUT_HANDLE);
    }
    PROCESS_INFORMATION process{};
    const BOOL ok = CreateProcessW(
        runner.c_str(), command.data(), nullptr, nullptr, log!=INVALID_HANDLE_VALUE,
        CREATE_NO_WINDOW, nullptr, game_dir.c_str(), &startup, &process);
    const DWORD launch_error=ok?0:GetLastError();
    if(log!=INVALID_HANDLE_VALUE)CloseHandle(log);
    if (!ok) {
        std::fprintf(stderr, "CreateProcessW failed: %lu\n",
                     static_cast<unsigned long>(launch_error));
        return false;
    }
    CloseHandle(process.hThread);
    std::fprintf(stderr,"Game started (process %lu); log: %s\n",
                 static_cast<unsigned long>(process.dwProcessId),log_path.string().c_str());
    CloseHandle(process.hProcess);
    return true;

#else

    std::vector<std::string> args;
    args.push_back(runner.string());
    args.push_back(bios.string());

    args.push_back("--interactive");

    append_arg(args, NDS_TITLE_FIRMWARE ? "--firmware-path" : "--rom", rom);
    if (NDS_TITLE_FIRMWARE) {
        append_arg(args, "--bios7-path", mods.bios7_path);
        append_arg(args, "--bios9-path", mods.bios9_path);
    }
    append_arg(args, "--config", config.string());
    append_arg(args, "--screen-layout",
               mods.single_screen ? "pip" : runner_screen_layout_arg(display_layout));
    if (mods.single_screen) append_arg(args, "--single-screen", fit_single ? "fit" : "fixed");
    if (fit_single) append_arg(args, "--widescreen-width", "684");
    append_arg(args, "--pip-corner", title_pip_corner_arg(display_layout));
    append_arg(args, "--pip-main-screen", nds_launcher_pip_main_arg(display_layout,kPipCapabilities));
    append_arg(args, "--fullscreen", runner_fullscreen_arg(fullscreen));
    append_arg(args, "--adaptive-widescreen", adaptive && NDS_TITLE_WIDESCREEN ? NDS_TITLE_ADAPTIVE : "none");
    if (const int width = runner_widescreen_width_arg(mods); width > 0)
        append_arg(args, "--widescreen-width", std::to_string(width));
    append_arg(args, "--internal-resolution",
               std::to_string(mods.hd_rendering
                                  ? mods.internal_resolution : 1));
    append_arg(args, "--texture-upscale",
               std::to_string(!kNativeGlPreview && mods.hd_rendering
                                  ? mods.texture_upscale : 1));
    append_arg(args, "--frame-interpolation",
               blend ? "blend" : "off");
    append_arg(args, "--supersampling", std::to_string(supersampling));
    append_arg(args, "--antialiasing", std::to_string((std::max)(antialiasing,
        mods.hd_rendering ? mods.hd_antialiasing : 0)));
    append_arg(args, "--relative-mouse-touch",
               mods.prime_controls ? "on" : "off");
    append_arg(args, "--relative-mouse-sensitivity",
               std::to_string(mods.mouse_sensitivity));
    append_arg(args, "--relative-mouse-invert-y",
               mods.mouse_invert_y ? "on" : "off");
    append_arg(args, "--relative-mouse-fire-key", "l");
    append_arg(args, "--mph-prime-controls",
               mods.prime_controls ? "on" : "off");
    append_arg(args, "--mph-prime-unified-window-focus",
               mods.cross_window_mouse_capture ? "on" : "off");
    append_arg(args, "--mph-virtual-stylus-sensitivity",
               std::to_string(mods.virtual_stylus_sensitivity));
    append_arg(args, "--mph-pad-aim-sensitivity",
               std::to_string(mods.pad_aim_sensitivity));
    append_arg(args, "--startup-mode", "automatic");
    append_arg(args, "--boot", NDS_TITLE_FIRMWARE ? "firmware" : "direct");
    append_arg(args, "--network", profile.network);
    if(!review_port.empty())append_arg(args,"--port",review_port);
    append_arg(args, "--wfc", profile.wfc);
    append_arg(args, "--wfc-provider", profile.wfc_provider);
    append_arg(args, "--firmware-state-path", firmware_state.string());
    if (!save_path.empty()) append_arg(args,"--save-path",save_path.string());
    append_arg(args, "--diagnostics", mods.diagnostics ? "on" : "off");
    append_arg(args, "--diagnostics-dir", diagnostics_dir.string());
    for(const auto& [name,value]:stylus_launch_args(mods))append_arg(args,name,value);
    append_arg(args, "--runtime-settings-path",
               mods.settings_path.string());
    append_savestate_dir_arg(args, data_dir);

    if (!NDS_TITLE_FIRMWARE && valid_player_name(mods.player_name))
        append_arg(args, "--player-name", mods.player_name);

    if (no_dumps_mode) {
        args.push_back("--freebios");
        args.push_back("--generated-firmware");
    }

    append_binding_args(args, mods);
    append_live_overlay_args(args, game_dir);

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (std::string& arg : args)
        argv.push_back(arg.data());
    argv.push_back(nullptr);

    if (access(runner.c_str(), X_OK) != 0) {
        std::fprintf(stderr, "Cannot run %s: %s\n", runner.c_str(),
                     std::strerror(errno));
        return false;
    }
    if (chdir(data_dir.c_str()) != 0) {
        std::fprintf(stderr, "Cannot open %s: %s\n", data_dir.c_str(),
                     std::strerror(errno));
        return false;
    }
    ScopedRendererEnv renderer_env(runner_renderer_policy_arg(mods));
    // Keep the normal launch's startup/exit diagnostics available even though
    // a desktop launch has no terminal, as on Windows.
    std::error_code log_error;
    std::filesystem::create_directories(diagnostics_dir, log_error);
    const auto log_path = diagnostics_dir / (
        "runner-" + std::to_string(getpid()) + "-" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()) +
        ".log");
    const int log = open(log_path.c_str(),
                         O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    std::fprintf(stderr, "Game started (process %lu); log: %s\n",
                 static_cast<unsigned long>(getpid()),
                 log >= 0 ? log_path.c_str() : "(standard error)");
    std::fflush(nullptr);
    const int terminal = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
    if (log >= 0) {
        dup2(log, STDOUT_FILENO);
        dup2(log, STDERR_FILENO);
    }
    // The game replaces the launcher instead of outliving it. Whatever started
    // the launcher (Steam, a desktop, an AppImage runtime that removes its
    // extracted files when its child exits) therefore waits for the game.
    execve(runner.c_str(), argv.data(), environ);
    const int launch_error = errno;
    if (terminal >= 0) {
        dup2(terminal, STDOUT_FILENO);
        dup2(terminal, STDERR_FILENO);
        close(terminal);
    }
    std::fprintf(stderr, "Cannot start the game: %s\n",
                 std::strerror(launch_error));
    return false;
#endif
}

void apply_saved_launcher_settings(
    const ModState& state, RecompLauncherCSettings* settings) {
    if (!settings) return;
    settings->window_scale = state.window_scale;
    std::copy(state.keyboard_bindings.begin(), state.keyboard_bindings.end(), settings->player_key_bind[0]);
    std::copy(state.gamepad_bindings.begin(), state.gamepad_bindings.end(), settings->player_pad_bind[0]);
    settings->display_layout = title_layout_index(state.display_layout);
    settings->fullscreen = state.fullscreen;
    settings->linear_filter = state.linear_filter ? 1 : 0;
    settings->supersampling = state.supersampling;
    settings->antialiasing = state.antialiasing;
    settings->renderer =
        renderer_type_to_settings_index(state.renderer_type.c_str());
    settings->volume = state.volume;
#if defined(RECOMP_LAUNCHER_HAS_VIRTUAL_STYLUS)
    settings->virtual_stylus=state.virtual_stylus;
    std::copy(state.virtual_stylus_keys.begin(),state.virtual_stylus_keys.end(),settings->assist_key_bind);
    std::copy(state.virtual_stylus_pad.begin(),state.virtual_stylus_pad.end(),settings->assist_pad_bind);
#endif
    settings->player_src[0] = state.player_src;
    copy_text(settings->player_gamepad_guid[0],
              state.player_gamepad_guid.c_str());
}

void capture_launcher_settings(
    ModState* state, const RecompLauncherCSettings& settings) {
    if (!state) return;
    state->window_scale = settings.window_scale;
    std::copy_n(settings.player_key_bind[0], state->keyboard_bindings.size(), state->keyboard_bindings.begin());
    std::copy_n(settings.player_pad_bind[0], state->gamepad_bindings.size(), state->gamepad_bindings.begin());
    state->display_layout = title_layout_index(settings.display_layout);
    state->fullscreen = settings.fullscreen;
    state->linear_filter = settings.linear_filter != 0;
    state->supersampling = settings.supersampling;
    state->antialiasing = settings.antialiasing;
    state->renderer_type = settings_index_to_renderer_type(settings.renderer);
    state->volume = settings.volume;
#if defined(RECOMP_LAUNCHER_HAS_VIRTUAL_STYLUS)
    state->virtual_stylus=settings.virtual_stylus;
    std::copy_n(settings.assist_key_bind,2,state->virtual_stylus_keys.begin());
    std::copy_n(settings.assist_pad_bind,2,state->virtual_stylus_pad.begin());
#endif
    state->player_src = settings.player_src[0];
    state->player_gamepad_guid = settings.player_gamepad_guid[0];
}

}  // namespace

#ifndef NDS_APPLICATION_NO_MAIN
int main(int argc, char** argv) {
    (void)argc;

    RecompLauncherCSettings settings{};
    settings.output_method = 2;
    settings.window_scale = 3;
    settings.fullscreen = 0;
    settings.linear_filter = 0;
    settings.widescreen = NDS_TITLE_WIDESCREEN;
    settings.widescreen_hud = 1;
    settings.enable_audio = 1;
    settings.audio_freq = 32768;
    settings.volume = 100;
    settings.player_src[0] = 2;
    settings.display_layout = NDS_TITLE_SCREEN_LAYOUT;
    settings.supersampling = 1;
    settings.antialiasing = 0;
    settings.renderer = renderer_type_to_settings_index(kDefaultRendererType);
    std::copy(kNdsDefaultKeys.begin(), kNdsDefaultKeys.end(), settings.player_key_bind[0]);
    std::copy(kNdsDefaultPad.begin(), kNdsDefaultPad.end(), settings.player_pad_bind[0]);
#if defined(RECOMP_LAUNCHER_HAS_VIRTUAL_STYLUS)
    settings.virtual_stylus=0;
    settings.assist_key_bind[0]=SDL_SCANCODE_TAB;
    settings.assist_pad_bind[0]=RECOMP_LAUNCHER_PAD_AXIS(4,1);
    settings.assist_pad_bind[1]=RECOMP_LAUNCHER_PAD_BUTTON(0);
#endif
    const RecompLauncherCSettings default_settings = settings;

    static const char* const sha1[] = {
        NDS_TITLE_ROM_SHA1,
    };

    std::vector<const char*> renderer_labels;
    for(const auto& choice:kRendererChoices)renderer_labels.push_back(choice.label);
    const std::filesystem::path exe = std::filesystem::weakly_canonical(
        std::filesystem::absolute(argv[0])).parent_path();

    std::filesystem::path data_dir = exe;
#ifndef _WIN32
    if (const char* env = std::getenv("NDS_DATA_DIR");
        env && env[0])
        data_dir = std::filesystem::absolute(env);
#endif

    ModState mod_state{};
    mod_state.settings_path = mod_settings_path();
    if (NDS_TITLE_LEGACY_SETTINGS[0] &&
        !std::filesystem::exists(mod_state.settings_path)) {
        const auto legacy = data_dir / NDS_TITLE_LEGACY_SETTINGS;
        if (std::filesystem::is_regular_file(legacy)) {
            // Read the old file once through the shared parser, then persist
            // future choices at the shared path. The original is untouched.
            mod_state.settings_path = legacy;
            load_mod_state(mod_state);
            mod_state.settings_path = mod_settings_path();
        }
    }
    mod_state.catalog=rmod_create();
    const auto catalog_root=mod_state.settings_path.parent_path()/"mods";
    if(!mod_state.catalog ||
       !rmod_register_plugin(mod_state.catalog,"nds.memory-plan","",+[]{}) ||
#if defined(NDS_ENABLE_VISUAL_REMIX)
       !rmod_register_plugin(mod_state.catalog,"ndsrecomp.visual_remix","",+[]{}) ||
#endif
       !rmod_initialize(mod_state.catalog,catalog_root.string().c_str(),NDS_TITLE_GAME_ID,NDS_TITLE_ROM_SHA256)) {
        std::fprintf(stderr,"Cannot open mods: %s\n",rmod_error(mod_state.catalog));return 3;
    }
    mod_state.default_bios_dir = data_dir / "bios";
    load_mod_state(mod_state);
    if (NDS_TITLE_FIRMWARE && NDS_TITLE_LEGACY_INPUTS[0] &&
        !std::filesystem::exists(mod_state.settings_path)) {
        std::ifstream prior(data_dir / NDS_TITLE_LEGACY_INPUTS);
        std::getline(prior, mod_state.rom_path);
        std::getline(prior, mod_state.bios7_path);
        std::getline(prior, mod_state.bios9_path);
    }
    if (!NDS_TITLE_WIDESCREEN) mod_state.adaptive_widescreen = false;
    if (!NDS_TITLE_PRIME_CONTROLS) mod_state.prime_controls = false;
    if (!NDS_TITLE_HD_RENDERING) mod_state.hd_rendering = false;
    if (!NDS_TITLE_FRAME_INTERPOLATION) mod_state.frame_interpolation = false;
    apply_saved_launcher_settings(mod_state, &settings);
    RecompLauncherCModProvider mod_provider = make_mod_provider(&mod_state);
    copy_text(settings.bios_path, mod_state.bios_path.c_str());
    copy_text(settings.player_name, mod_state.player_name.c_str());

    // Read-only identity detail for the dashboard ONLINE card. Prefer the
    // mutable profile once it has been seeded; generated mode falls back to
    // the installation identity before that first launch.
    const std::filesystem::path selected_bios =
        mod_state.bios_path.empty()
            ? mod_state.default_bios_dir
            : bios_dir_from_setting(mod_state.bios_path.c_str());
    bool generated_identity = false;
    if (mod_state.bios_path.empty()) {
        bool conventional_dumps = true;
        for (const NdsDump& dump : kNdsDumps) {
            if (!std::filesystem::is_regular_file(selected_bios / dump.file))
                conventional_dumps = false;
        }
        generated_identity = !conventional_dumps;
    }
    std::string identity_mac = read_firmware_state_mac(firmware_state_path(
        mod_state.settings_path, generated_identity));
    if (identity_mac.empty() && generated_identity)
        identity_mac = read_identity_mac(selected_bios);
    const std::string identity_detail =
        !identity_mac.empty()
            ? "Console MAC: " + identity_mac +
                  (generated_identity
                       ? " (generated identity)" : " (firmware profile)")
            : std::string("Console MAC: from the firmware dump, or created "
                          "on the first no-dump launch.");

    RecompLauncherCGameInfo game{};
    launcher_profile_apply("nds", &game);
    game.default_settings = &default_settings;
    // MPH has Nintendo WFC online play, so it opts into the dashboard
    // ONLINE identity card (most DS titles never set this).
    game.has_player_name = NDS_TITLE_ONLINE;
    game.identity_detail = identity_detail.c_str();
    game.name = NDS_TITLE_NAME;
    game.region = NDS_TITLE_REGION;
    game.known_sha1_hex = sha1;
    game.num_known_sha1 = std::size(sha1);
    game.widescreen_supported = 0;
    game.has_renderer = 1;
    game.renderer_labels = renderer_labels.data();
    game.num_renderers = std::size(renderer_labels);
    game.lock_device = 0;
    game.hide_rebind = 0;
    game.display_layout_labels = kTitleScreenLayoutLabels;
    game.num_display_layouts = nds_launcher_screen_layout_count(kPipCapabilities);
    game.mods = &mod_provider;
    game.bios_verify = nds_bios_verify;
    game.persist_setup = nds_persist_setup;
    game.persist_setup_ctx = &mod_state;
    if (NDS_TITLE_FIRMWARE) {
        static const char* firmware_patterns[] = {"*.bin", "*.rom"};
        game.rom_noun = "firmware";
        game.rom_filter_desc = "Nintendo DS firmware";
        game.rom_patterns = firmware_patterns;
        game.num_rom_patterns = std::size(firmware_patterns);
        game.rom_read = read_firmware;
        game.rom_read_free = +[](void*, uint8_t* bytes) { std::free(bytes); };
        game.known_sha1_hex = nullptr;
        game.num_known_sha1 = 0;
        game.has_bios = 0;
        game.bios_verify = nullptr;
    }

    // beads-lqa.3: prefer the remembered pick, fall back to the bundled dump
    // next to the exe. A remembered path whose file is gone falls back too,
    // so a moved or deleted ROM presents the bundled default rather than a
    // stale selection the user cannot launch.
    std::filesystem::path default_rom =
        data_dir / NDS_TITLE_ROM_NAME;
    std::error_code rom_error;
    if (!std::filesystem::is_regular_file(default_rom, rom_error)) {
        const std::filesystem::path adjacent = first_adjacent_rom(data_dir);
        if (!adjacent.empty())
            default_rom = adjacent;
    }
    if (!mod_state.rom_path.empty()) {
        rom_error.clear();
        const std::filesystem::path remembered(mod_state.rom_path);
        if (std::filesystem::is_regular_file(remembered, rom_error))
            default_rom = remembered;
    }
    if(NDS_TITLE_FIRMWARE && firmware_image_valid(default_rom)) {
        const auto utf8=default_rom.u8string();
        mod_state.rom_path.assign(utf8.begin(),utf8.end());
        if(!ensure_firmware_catalog(mod_state,mod_state.rom_path.c_str())) {
            std::fprintf(stderr,"%s\n",mod_state.last_error.c_str());return 3;
        }
    }
    char selected_rom[1024]{};
    const int result = recomp_launcher_run_window(
        NDS_TITLE_NAME " - Launcher", &settings, &game,
        exe.string().c_str(), default_rom.string().c_str(),
        selected_rom, sizeof(selected_rom));
    if (result == 2) {
        std::fprintf(stderr, "recomp-ui unavailable\n");
        return 2;
    }
    // The UI's final BIOS selection is authoritative for this launch even if
    // a persist callback was missed (persistence is best-effort UX).
    mod_state.bios_path = settings.bios_path;
    // Same for the ROM (beads-lqa.3). PLAY can be pressed without the persist
    // callback ever firing for the ROM, so treat what we are about to launch
    // as the thing to remember.
    if (selected_rom[0]) mod_state.rom_path = selected_rom;
    // Same for launcher-owned settings: the shared UI returns final values in
    // settings, but MPH owns this settings file and the runner launch args.
    capture_launcher_settings(&mod_state, settings);
    // Same for the ONLINE card's player name. An invalid entry is surfaced
    // and dropped rather than silently reshaped or allowed to block launch.
    {
        const std::string typed = settings.player_name;
        if (!typed.empty() && !valid_player_name(typed)) {
#ifdef _WIN32
            MessageBoxW(nullptr,
                L"The player name must be 1-10 characters: letters, digits, "
                L"spaces, and common punctuation. Launching with the default "
                L"name instead.",
                NDS_TITLE_WNAME,
                MB_OK | MB_ICONINFORMATION);
#else
            std::fprintf(stderr,
                "The player name must be 1-10 characters: letters, digits, "
                "spaces, and common punctuation. Launching with the default "
                "name instead.\n");
#endif
            mod_state.player_name.clear();
        } else {
            mod_state.player_name = typed;
        }
        if (!save_mod_state(mod_state)) {
            std::fprintf(stderr, "%s\n", mod_state.last_error.c_str());
            return 3;
        }
    }
    if (result == 1) return 0;
    if (NDS_TITLE_FIRMWARE) {
        // The firmware is the primary title input, never an inserted cart.
        // BIOS choices are remembered independently, including separate folders.
        if (!select_firmware_bios(std::filesystem::u8path(selected_rom), mod_state.bios7_path, kNdsDumps[1]) ||
            !select_firmware_bios(std::filesystem::u8path(selected_rom), mod_state.bios9_path, kNdsDumps[0])) return 3;
        if (!save_mod_state(mod_state)) return 3;
    }
    return launch_runner(exe, selected_rom, settings.display_layout,
                         settings.fullscreen,
                         mod_state.adaptive_widescreen,
                         mod_state,
                         settings.supersampling,
                         settings.antialiasing,
                         sha1[0]) ? 0 : 3;
}
#endif
