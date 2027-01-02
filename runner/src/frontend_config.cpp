#include "frontend.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>

#include "gpu2d_window.h"
#include "toml.hpp"

namespace {

std::string lower_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    return value;
}

}  // namespace

bool nds_save_runtime_settings(const NdsFrontendOptions& options,
                                bool mouse_changed, bool gap_changed) {
    if (!mouse_changed && !gap_changed) return true;
    if (options.runtime_settings_path.empty()) return false;
    const std::filesystem::path path(options.runtime_settings_path);
    std::error_code error;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), error);
        if (error) return false;
    }
    const std::string sensitivity = "mouse_sensitivity=" +
        std::to_string(options.relative_mouse_sensitivity);
    const std::string gap = std::string("screen_gap=") + (options.screen_gap ? "true" : "false");
    const std::string gap_size = "screen_gap_size=" + std::to_string(nds_screen_gap_size(options.screen_gap_size));
    bool saw_version = false, saw_sensitivity = !mouse_changed, saw_gap = !gap_changed, saw_gap_size = !gap_changed;
    std::vector<std::string> lines;
    {
        std::ifstream file(path);
        if (!file && std::filesystem::exists(path)) return false;
        std::string line;
        while (std::getline(file, line)) {
            const size_t equals = line.find('=');
            const std::string key = line.substr(0, equals);
            if (key == "settings_version") saw_version = true;
            // Retired setting: Automatic Quality was removed, so a value left
            // by an older build is dropped whenever the file is rewritten.
            if (key == "automatic_quality") continue;
            if (key == "mouse_sensitivity" && mouse_changed) {
                line = sensitivity;
                saw_sensitivity = true;
            }
            if (key == "screen_gap" && gap_changed) {
                line = gap;
                saw_gap = true;
            }
            if (key == "screen_gap_size" && gap_changed) {
                line = gap_size;
                saw_gap_size = true;
            }
            lines.push_back(line);
        }
        if (file.bad()) return false;
    }
    if (!saw_version) lines.insert(lines.begin(), "settings_version=12");
    if (!saw_sensitivity) lines.push_back(sensitivity);
    if (!saw_gap) lines.push_back(gap);
    if (!saw_gap_size) lines.push_back(gap_size);
    std::ofstream file(path, std::ios::trunc);
    if (!file) return false;
    for (const auto& line : lines) file << line << '\n';
    return static_cast<bool>(file);
}

std::string nds_runtime_setting(const std::string& path, const std::string& key) {
    std::ifstream file{std::filesystem::path(path)};
    std::string line;
    while (std::getline(file, line))
        if (line.rfind(key + "=", 0) == 0) return line.substr(key.size() + 1);
    return {};
}

static bool nds_set_virtual_stylus_binding(std::string* target,
                                           const std::string& value) {
    if (!target || value.size() >= 64u) return false;
    *target = value;
    return true;
}

bool nds_parse_screen_layout(const std::string& value,
                             NdsScreenLayout* out) {
    if (!out) return false;
    const std::string normalized = lower_ascii(value);
    if (normalized == "stacked" || normalized == "combined" ||
        normalized == "single") {
        *out = NdsScreenLayout::Stacked;
        return true;
    }
    if (normalized == "separate" || normalized == "two-window" ||
        normalized == "two_windows") {
        *out = NdsScreenLayout::Separate;
        return true;
    }
    if (normalized == "pip" || normalized == "picture-in-picture") {
        *out = NdsScreenLayout::PictureInPicture;
        return true;
    }
    return false;
}

bool nds_parse_pip_corner(const std::string& value, NdsPipCorner* out) {
    if (!out) return false;
    const auto v = lower_ascii(value);
    if (v == "top-left") *out = NdsPipCorner::TopLeft;
    else if (v == "top-right") *out = NdsPipCorner::TopRight;
    else if (v == "bottom-left") *out = NdsPipCorner::BottomLeft;
    else if (v == "bottom-right") *out = NdsPipCorner::BottomRight;
    else return false;
    return true;
}
bool nds_parse_pip_main_screen(const std::string& value, NdsPipMainScreen* out) {
    if (!out) return false;
    const auto v = lower_ascii(value);
    if (v == "top") *out = NdsPipMainScreen::Top;
    else if (v == "bottom") *out = NdsPipMainScreen::Bottom;
    else return false;
    return true;
}
bool nds_parse_pip_inset(const std::string& value, NdsPipInset* out) {
    if (!out) return false;
    const auto v = lower_ascii(value);
    if (v == "overlay") *out = NdsPipInset::Overlay;
    else if (v == "beside") *out = NdsPipInset::Beside;
    else return false;
    return true;
}
const char* nds_pip_corner_name(NdsPipCorner value) {
    switch (value) {
        case NdsPipCorner::TopLeft: return "top-left";
        case NdsPipCorner::TopRight: return "top-right";
        case NdsPipCorner::BottomLeft: return "bottom-left";
        default: return "bottom-right";
    }
}
const char* nds_pip_main_screen_name(NdsPipMainScreen value) {
    return value == NdsPipMainScreen::Bottom ? "bottom" : "top";
}
bool nds_pip_swap_allowed(const NdsFrontendOptions& options) {
    return options.pip_allow_swap &&
        options.savestate_rom_sha1 != "691e00d9a5dd80b04f80cc7559503e8b06848785" &&
        options.savestate_rom_sha1 != "90164d1ac127ee5f9815ea4ae7de798c7b5fc629";
}

bool nds_parse_fullscreen_mode(const std::string& value,
                               NdsFullscreenMode* out) {
    if (!out) return false;
    const std::string normalized = lower_ascii(value);
    if (normalized == "off") {
        *out = NdsFullscreenMode::Off;
        return true;
    }
    if (normalized == "borderless") {
        *out = NdsFullscreenMode::Borderless;
        return true;
    }
    if (normalized == "exclusive") {
        *out = NdsFullscreenMode::Exclusive;
        return true;
    }
    return false;
}

bool nds_apply_fullscreen_overrides(
    NdsFrontendOptions* options, const std::string& cli_fullscreen,
    NdsFullscreenOverrideError* error) {
    if (error) *error = NdsFullscreenOverrideError::None;
    if (!options) return false;
    if (const char* value = std::getenv("NDS_FULLSCREEN")) {
        if (!nds_parse_fullscreen_mode(value, &options->fullscreen)) {
            if (error) *error = NdsFullscreenOverrideError::Environment;
            return false;
        }
    }
    if (!cli_fullscreen.empty() &&
        !nds_parse_fullscreen_mode(cli_fullscreen, &options->fullscreen)) {
        if (error) *error = NdsFullscreenOverrideError::CommandLine;
        return false;
    }
    return true;
}

bool nds_parse_adaptive_screens(const std::string& value, uint8_t* out) {
    if (!out) return false;
    const std::string normalized = lower_ascii(value);
    if (normalized == "none" || normalized == "off") {
        *out = NDS_ADAPTIVE_NONE;
        return true;
    }
    if (normalized == "top") {
        *out = NDS_ADAPTIVE_TOP;
        return true;
    }
    if (normalized == "bottom") {
        *out = NDS_ADAPTIVE_BOTTOM;
        return true;
    }
    if (normalized == "both") {
        *out = NDS_ADAPTIVE_BOTH;
        return true;
    }
    return false;
}

bool nds_parse_widescreen_width(const std::string& value, uint16_t* out) {
    if (!out || value.empty()) return false;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (!end || *end != '\0' ||
        (parsed != 256 && parsed != 320 && parsed != 342 &&
         parsed != 288 && parsed != 384 && parsed != 448 && parsed != 684)) {
        return false;
    }
    *out = static_cast<uint16_t>(parsed);
    return true;
}

bool nds_parse_supersampling(const std::string& value, uint8_t* out) {
    if (!out || value.empty()) return false;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (!end || *end != '\0' || parsed < 1 || parsed > 4) return false;
    *out = static_cast<uint8_t>(parsed);
    return true;
}

bool nds_parse_internal_resolution(const std::string& value, uint8_t* out) {
    if (!out || value.empty()) return false;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (!end || *end != '\0' || parsed < 1 || parsed > 12) return false;
    *out = static_cast<uint8_t>(parsed);
    return true;
}

bool nds_parse_texture_upscale(const std::string& value, uint8_t* out) {
    if (!out || value.empty()) return false;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (!end || *end != '\0' ||
        (parsed != 1 && parsed != 2 && parsed != 4)) {
        return false;
    }
    *out = static_cast<uint8_t>(parsed);
    return true;
}

bool nds_parse_frame_interpolation(const std::string& value,
                                   NdsFrameInterpolation* out) {
    if (!out) return false;
    const std::string normalized = lower_ascii(value);
    if (normalized == "off" || normalized == "none" || normalized == "0") {
        *out = NdsFrameInterpolation::Off;
        return true;
    }
    if (normalized == "blend") {
        *out = NdsFrameInterpolation::Blend;
        return true;
    }
    return false;
}

bool nds_parse_antialiasing(const std::string& value, uint8_t* out) {
    if (!out || value.empty()) return false;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (!end || *end != '\0' ||
        (parsed != 0 && parsed != 2 && parsed != 4 && parsed != 8)) {
        return false;
    }
    *out = static_cast<uint8_t>(parsed);
    return true;
}

bool nds_parse_on_off(const std::string& value, bool* out) {
    if (!out) return false;
    const std::string normalized = lower_ascii(value);
    if (normalized == "on" || normalized == "true" || normalized == "1" ||
        normalized == "yes") {
        *out = true;
        return true;
    }
    if (normalized == "off" || normalized == "false" || normalized == "0" ||
        normalized == "no") {
        *out = false;
        return true;
    }
    return false;
}

bool nds_parse_screen_gap_size(const std::string& value, int* out) {
    if (!out || value.empty()) return false;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0') return false;
    *out = nds_screen_gap_size(static_cast<int>(std::clamp(parsed, 0L, 1000L)));
    return true;
}

bool nds_parse_mouse_sensitivity(const std::string& value, uint16_t* out) {
    if (!out || value.empty()) return false;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (!end || *end != '\0' || parsed < 10 || parsed > 400) return false;
    *out = static_cast<uint16_t>(parsed);
    return true;
}

bool nds_parse_mouse_fire_key(const std::string& value, uint16_t* out) {
    if (!out) return false;
    const std::string normalized = lower_ascii(value);
    if (normalized == "none" || normalized == "off") {
        *out = 0;
        return true;
    }
    if (normalized == "a") *out = 1u << 0;
    else if (normalized == "b") *out = 1u << 1;
    else if (normalized == "r") *out = 1u << 8;
    else if (normalized == "l") *out = 1u << 9;
    else if (normalized == "x") *out = 1u << 10;
    else if (normalized == "y") *out = 1u << 11;
    else return false;
    return true;
}

namespace {

std::string NdsMphPrimeControlBindings::* mph_binding_member(
    const std::string& action) {
    using B = NdsMphPrimeControlBindings;
    if (action == "move-forward") return &B::move_forward;
    if (action == "move-back") return &B::move_back;
    if (action == "move-left") return &B::move_left;
    if (action == "move-right") return &B::move_right;
    if (action == "jump") return &B::jump;
    if (action == "morph-ball") return &B::morph_ball;
    if (action == "boost-zoom") return &B::boost_zoom;
    if (action == "scan-visor") return &B::scan_visor;
    if (action == "ui-left") return &B::ui_left;
    if (action == "ui-right") return &B::ui_right;
    if (action == "ui-ok") return &B::ui_ok;
    if (action == "shoot") return &B::shoot;
    if (action == "scan-shoot") return &B::scan_shoot;
    if (action == "beam") return &B::beam;
    if (action == "missile") return &B::missile;
    if (action == "weapon1") return &B::weapon1;
    if (action == "weapon2") return &B::weapon2;
    if (action == "weapon3") return &B::weapon3;
    if (action == "weapon4") return &B::weapon4;
    if (action == "weapon5") return &B::weapon5;
    if (action == "weapon6") return &B::weapon6;
    if (action == "virtual-stylus") return &B::virtual_stylus;
    if (action == "menu") return &B::menu;
    return nullptr;
}

}  // namespace

NdsMphPrimeControlBindings nds_default_mph_pad_bindings() {
    NdsMphPrimeControlBindings pad;
    // Movement comes from the left stick / D-pad natively; keep the four
    // move actions unbound so the D-pad stays a plain D-pad.
    pad.move_forward = "None";
    pad.move_back = "None";
    pad.move_left = "None";
    pad.move_right = "None";
    pad.jump = "Pad A";
    pad.morph_ball = "Pad B";
    pad.boost_zoom = "Pad RB";
    pad.scan_visor = "Pad R3";
    pad.ui_left = "None";
    pad.ui_right = "None";
    pad.ui_ok = "Pad Y";
    pad.shoot = "Pad RT";
    pad.scan_shoot = "Pad LT";
    pad.beam = "Pad LB";
    pad.missile = "Pad X";
    pad.weapon1 = "None";
    pad.weapon2 = "None";
    pad.weapon3 = "None";
    pad.weapon4 = "None";
    pad.weapon5 = "None";
    pad.weapon6 = "None";
    // Clicking the left stick switches the right stick between aim and touch.
    pad.virtual_stylus = "Pad L3";
    pad.menu = "Pad Start";
    return pad;
}

bool nds_set_mph_prime_binding(NdsFrontendOptions* options,
                               const std::string& action,
                               const std::string& value) {
    if (!options || value.size() >= 64u) return false;
    const auto member = mph_binding_member(action);
    if (!member) return false;
    options->mph_bindings.*member = value;
    return true;
}

bool nds_set_mph_prime_pad_binding(NdsFrontendOptions* options,
                                   const std::string& action,
                                   const std::string& value) {
    if (!options || value.size() >= 64u) return false;
    const auto member = mph_binding_member(action);
    if (!member) return false;
    options->mph_pad_bindings.*member = value;
    return true;
}

bool nds_parse_cartridge_save_type(const std::string& value,
                                   NdsCartridgeSaveType* out) {
    if (!out) return false;
    const std::string normalized = lower_ascii(value);
    if (normalized == "none") {
        *out = NdsCartridgeSaveType::None;
        return true;
    }
    if (normalized == "eeprom-tiny" || normalized == "eeprom_tiny") {
        *out = NdsCartridgeSaveType::EepromTiny;
        return true;
    }
    if (normalized == "eeprom") {
        *out = NdsCartridgeSaveType::Eeprom;
        return true;
    }
    if (normalized == "flash") {
        *out = NdsCartridgeSaveType::Flash;
        return true;
    }
    return false;
}

bool nds_parse_ipv4(const std::string& value, uint32_t* out) {
    if (!out || value.empty()) return false;
    uint32_t octets[4] = {0, 0, 0, 0};
    size_t pos = 0;
    for (int i = 0; i < 4; ++i) {
        if (pos >= value.size() || !std::isdigit(static_cast<unsigned char>(value[pos])))
            return false;
        size_t start = pos;
        while (pos < value.size() && std::isdigit(static_cast<unsigned char>(value[pos])))
            ++pos;
        const std::string digits = value.substr(start, pos - start);
        if (digits.size() > 1 && digits[0] == '0') return false;  // no leading zeros
        if (digits.size() > 3) return false;
        const long v = std::strtol(digits.c_str(), nullptr, 10);
        if (v < 0 || v > 255) return false;
        octets[i] = static_cast<uint32_t>(v);
        if (i < 3) {
            if (pos >= value.size() || value[pos] != '.') return false;
            ++pos;
        }
    }
    if (pos != value.size()) return false;  // trailing garbage
    *out = (octets[0] << 24) | (octets[1] << 16) | (octets[2] << 8) | octets[3];
    return true;
}

bool nds_parse_network_backend(const std::string& value, std::string* out) {
    if (!out) return false;
    const std::string normalized = lower_ascii(value);
    // Wiimmfi M8 added "replay"; M7 wires "pcap" when the runner is built
    // with NDS_ENABLE_PCAP_BACKEND. Builds without that flag reject pcap at
    // main.cpp's bridge-construction validation.
    if (normalized == "slirp" || normalized == "pcap" ||
        normalized == "replay") {
        *out = normalized;
        return true;
    }
    return false;
}

bool nds_parse_startup_mode(const std::string& value,
                            NdsStartupMode* out) {
    if (!out) return false;
    const std::string normalized = lower_ascii(value);
    if (normalized == "preserve" || normalized == "firmware" ||
        normalized == "default") {
        *out = NdsStartupMode::Preserve;
        return true;
    }
    if (normalized == "manual" || normalized == "menu") {
        *out = NdsStartupMode::Manual;
        return true;
    }
    if (normalized == "automatic" || normalized == "auto" ||
        normalized == "slot-1" || normalized == "slot1") {
        *out = NdsStartupMode::Automatic;
        return true;
    }
    return false;
}

bool nds_parse_boot_mode(const std::string& value, NdsBootMode* out) {
    if (!out) return false;
    const std::string normalized = lower_ascii(value);
    if (normalized == "lle" || normalized == "default") {
        *out = NdsBootMode::Lle;
        return true;
    }
    if (normalized == "direct") {
        *out = NdsBootMode::Direct;
        return true;
    }
    if (normalized == "firmware") {
        *out = NdsBootMode::Firmware;
        return true;
    }
    return false;
}

bool nds_parse_instance_index(const std::string& value, uint32_t* out) {
    if (!out || value.empty()) return false;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (!end || *end != '\0' || parsed < 0 || parsed > 255) return false;
    *out = static_cast<uint32_t>(parsed);
    return true;
}

bool nds_parse_local_wireless_base_port(const std::string& value,
                                        uint16_t* out) {
    if (!out || value.empty()) return false;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (!end || *end != '\0' || parsed < 1024 || parsed > 65520)
        return false;
    *out = static_cast<uint16_t>(parsed);
    return true;
}

const char* nds_screen_layout_name(NdsScreenLayout value) {
    return value == NdsScreenLayout::Separate ? "separate" :
           value == NdsScreenLayout::PictureInPicture ? "pip" : "stacked";
}

const char* nds_frame_interpolation_name(NdsFrameInterpolation value) {
    return value == NdsFrameInterpolation::Blend ? "blend" : "off";
}

const char* nds_fullscreen_mode_name(NdsFullscreenMode value) {
    switch (value) {
        case NdsFullscreenMode::Borderless: return "borderless";
        case NdsFullscreenMode::Exclusive: return "exclusive";
        default: return "off";
    }
}

const char* nds_startup_mode_name(NdsStartupMode value) {
    switch (value) {
        case NdsStartupMode::Manual: return "manual";
        case NdsStartupMode::Automatic: return "automatic";
        default: return "preserve";
    }
}

const char* nds_boot_mode_name(NdsBootMode value) {
    switch (value) {
    case NdsBootMode::Firmware: return "firmware";
    case NdsBootMode::Direct: return "direct";
    case NdsBootMode::Lle: return "lle";
    }
    return "lle";
}

const char* nds_adaptive_screens_name(uint8_t value) {
    switch (value & NDS_ADAPTIVE_BOTH) {
        case NDS_ADAPTIVE_TOP: return "top";
        case NDS_ADAPTIVE_BOTTOM: return "bottom";
        case NDS_ADAPTIVE_BOTH: return "both";
        default: return "none";
    }
}

bool nds_load_frontend_config(const std::string& path,
                              NdsFrontendOptions* options,
                              std::string* error) {
    if (!options) return false;
    toml::table root;
    try {
        root = toml::parse_file(path);
    } catch (const toml::parse_error& e) {
        if (error) *error = e.description();
        return false;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }

    if (const toml::table* game = root["game"].as_table()) {
        options->title_id = (*game)["id"].value_or(std::string{});
        if (const auto value = (*game)["sha1"].value<std::string>()) {
            const bool invalid_length = value->size() != 40u;
            const bool invalid_character = std::any_of(
                value->begin(), value->end(), [](unsigned char c) {
                    return !(c >= static_cast<unsigned char>('0') &&
                             c <= static_cast<unsigned char>('9')) &&
                           !(c >= static_cast<unsigned char>('a') &&
                             c <= static_cast<unsigned char>('f'));
                });
            if (invalid_length || invalid_character) {
                if (error) {
                    *error =
                        "game.sha1 must be exactly 40 lowercase hex digits";
                }
                return false;
            }
            options->expected_rom_sha1 = *value;
        }
    }

    if (const toml::node* node = root.get("execution")) {
        const toml::table* execution = node->as_table();
        const auto arm9 = execution ? (*execution)["arm9"].value<std::string>() : std::nullopt;
        if (!arm9 || (*arm9 != "function-native" && *arm9 != "jit")) {
            if (error) *error = "execution.arm9 must be function-native or jit";
            return false;
        }
        options->legacy_arm9 = *arm9 == "jit";
    }

    if (const toml::table* system = root["system"].as_table()) {
        if (const auto value =
                (*system)["startup_mode"].value<std::string>()) {
            if (!nds_parse_startup_mode(*value, &options->startup_mode)) {
                if (error) {
                    *error =
                        "system.startup_mode must be preserve, manual, or "
                        "automatic";
                }
                return false;
            }
        }
        if (const auto value = (*system)["boot"].value<std::string>()) {
            if (!nds_parse_boot_mode(*value, &options->boot_mode)) {
                if (error) {
                    *error = "system.boot must be lle, direct or firmware";
                }
                return false;
            }
        }
        if (const auto value = (*system)["generated_firmware"].value<bool>()) {
            options->generated_firmware = *value;
        }
        if (const auto value = (*system)["freebios"].value<bool>()) {
            options->freebios = *value;
        }
        // beads-yjp.16: the firmware console nickname. Stored raw here and
        // validated once in main.cpp, together with NDS_PLAYER_NAME and
        // --player-name, so one rule set covers all three sources and the
        // error message can name the value that actually won.
        if (const auto value = (*system)["player_name"].value<std::string>()) {
            options->player_name = *value;
        }
        if (const auto value = (*system)["instance_index"].value<int64_t>()) {
            if (!nds_parse_instance_index(std::to_string(*value),
                                          &options->instance_index)) {
                if (error) {
                    *error = "system.instance_index must be 0..255";
                }
                return false;
            }
        }
    }

    if (const toml::table* display = root["display"].as_table()) {
        if (const auto value = (*display)["fullscreen"].value<std::string>()) {
            if (!nds_parse_fullscreen_mode(*value, &options->fullscreen)) {
                if (error) {
                    *error =
                        "display.fullscreen must be off, borderless, or exclusive";
                }
                return false;
            }
        }
        if (const auto value =
                (*display)["screen_layout"].value<std::string>()) {
            if (!nds_parse_screen_layout(*value,
                                         &options->screen_layout)) {
                if (error) {
                    *error =
                        "display.screen_layout must be stacked, separate, or pip";
                }
                return false;
            }
        }
        if (const auto node = (*display)["screen_gap"]) {
            const auto flag = node.value_exact<bool>();
            if (!flag) {
                if (error) *error = "display.screen_gap must be true or false";
                return false;
            }
            options->screen_gap = *flag;
        }
        if (const auto node = (*display)["screen_gap_size"]) {
            const auto lines = node.value_exact<int64_t>();
            if (!lines) {
                if (error) *error = "display.screen_gap_size must be a whole number of lines";
                return false;
            }
            options->screen_gap_size = nds_screen_gap_size(static_cast<int>(std::clamp<int64_t>(*lines, 0, 1000)));
        }
        if (const auto value = (*display)["pip_corner"].value<std::string>()) {
            if (!nds_parse_pip_corner(*value, &options->pip_corner)) {
                if (error) *error = "display.pip_corner must be top-left, top-right, bottom-left, or bottom-right";
                return false;
            }
        }
        if (const auto value = (*display)["pip_main_screen"].value<std::string>()) {
            if (!nds_parse_pip_main_screen(*value, &options->pip_main_screen)) {
                if (error) *error = "display.pip_main_screen must be top or bottom";
                return false;
            }
        }
        if (const auto value = (*display)["pip_inset"].value<std::string>()) {
            if (!nds_parse_pip_inset(*value, &options->pip_inset)) {
                if (error) *error = "display.pip_inset must be overlay or beside";
                return false;
            }
        }
        if (const auto value = (*display)["pip_allow_swap"].value<bool>())
            options->pip_allow_swap = *value;
        if (const auto value =
                (*display)["adaptive_widescreen"].value<std::string>()) {
            if (!nds_parse_adaptive_screens(*value,
                                            &options->adaptive_screens)) {
                if (error) {
                    *error =
                        "display.adaptive_widescreen must be none, top, "
                        "bottom, or both";
                }
                return false;
            }
        }
        if (const auto value =
                (*display)["adaptive_capability"].value<std::string>()) {
            if (!nds_parse_adaptive_screens(*value,
                                            &options->adaptive_supported)) {
                if (error) {
                    *error =
                        "display.adaptive_capability must be none, top, "
                        "bottom, or both";
                }
                return false;
            }
        }
        if (const auto value =
                (*display)["adaptive_width"].value<int64_t>()) {
            uint16_t width = 0;
            if (!nds_parse_widescreen_width(std::to_string(*value), &width)) {
                if (error) {
                    *error =
                        "display.adaptive_width must be 256, 288, 320, 342, 384, "
                        "448, or 684";
                }
                return false;
            }
            if (options->adaptive_supported & NDS_ADAPTIVE_TOP)
                options->adaptive_max_width[0] = width;
            if (options->adaptive_supported & NDS_ADAPTIVE_BOTTOM)
                options->adaptive_max_width[1] = width;
        } else {
            if (options->adaptive_supported & NDS_ADAPTIVE_TOP)
                options->adaptive_max_width[0] = 448;
            if (options->adaptive_supported & NDS_ADAPTIVE_BOTTOM)
                options->adaptive_max_width[1] = 448;
        }
        if (const auto value =
                (*display)["adaptive_skybox_fill"].value<bool>()) {
            options->adaptive_skybox_fill = *value;
        }
        if (const auto value =
                (*display)["adaptive_hud_anchor"].value<bool>()) {
            options->adaptive_hud_anchor = *value;
        }
        if (const auto value =
                (*display)["adaptive_hud_gap_fill"].value<bool>()) {
            options->adaptive_hud_gap_fill = *value;
        }
        if (const auto value =
                (*display)["adaptive_center_native"].value<bool>()) {
            options->adaptive_center_native = *value;
        }
        if (const auto value =
                (*display)["adaptive_guest_culling"].value<bool>()) {
            options->adaptive_guest_culling = *value;
        }
        if (const auto value =
                (*display)["adaptive_center_max_polygons"].value<int64_t>()) {
            if (*value < 0 || *value > 2048) {
                if (error) {
                    *error =
                        "display.adaptive_center_max_polygons must be from "
                        "0 through 2048";
                }
                return false;
            }
            options->adaptive_center_max_polygons =
                static_cast<uint32_t>(*value);
        }
        if (const auto value =
                (*display)["adaptive_hud_center_width"].value<int64_t>()) {
            if (*value < 8 || *value > 256 || (*value & 7) != 0) {
                if (error) {
                    *error =
                        "display.adaptive_hud_center_width must be a "
                        "multiple of 8 from 8 through 256";
                }
                return false;
            }
            options->adaptive_hud_center_width =
                static_cast<uint16_t>(*value);
        }
        // Exact-length integer array within [lo, hi]; false with an error
        // naming the key when present but malformed.
        auto int_array = [&](const char* key, size_t size, int64_t lo,
                             int64_t hi, int16_t* out, bool* present) {
            *present = false;
            const toml::node* node = display->get(key);
            if (!node) return true;
            const toml::array* items = node->as_array();
            bool ok = items && items->size() == size;
            for (size_t i = 0; ok && i < size; ++i) {
                const auto item = (*items)[i].value<int64_t>();
                ok = item && *item >= lo && *item <= hi;
                if (ok) out[i] = static_cast<int16_t>(*item);
            }
            if (!ok) {
                if (error) {
                    *error = std::string("display.") + key + " must be " +
                             std::to_string(size) + " integers from " +
                             std::to_string(lo) + " through " +
                             std::to_string(hi);
                }
                return false;
            }
            *present = true;
            return true;
        };
        bool gap_source = false, gap_scroll = false;
        int16_t source[2] = {-1, -1};
        int16_t scroll[4] = {-1, -1, -1, -1};
        if (!int_array("adaptive_hud_gap_source", 2, 0, 255, source,
                       &gap_source) ||
            !int_array("adaptive_hud_gap_scroll_x", 4, -1, 511, scroll,
                       &gap_scroll))
            return false;
        if (gap_source) {
            const int center = options->adaptive_hud_center_width;
            if (!options->adaptive_hud_anchor ||
                !options->adaptive_hud_gap_fill ||
                !nds_gpu2d_adaptive_hud_gap_source_valid(0, source[0],
                                                         center) ||
                !nds_gpu2d_adaptive_hud_gap_source_valid(1, source[1],
                                                         center)) {
                if (error) {
                    *error =
                        "display.adaptive_hud_gap_source needs "
                        "adaptive_hud_anchor and adaptive_hud_gap_fill, and "
                        "one column in each outer anchored band (left of and "
                        "right of adaptive_hud_center_width)";
                }
                return false;
            }
            std::copy_n(source, 2, options->adaptive_hud_gap_source);
        }
        if (gap_scroll) {
            if (!gap_source) {
                if (error) {
                    *error =
                        "display.adaptive_hud_gap_scroll_x needs "
                        "display.adaptive_hud_gap_source";
                }
                return false;
            }
            std::copy_n(scroll, 4, options->adaptive_hud_gap_scroll_x);
        }
        if (const toml::node* node = display->get("adaptive_hud_gap_sway")) {
            const auto value = node->value<int64_t>();
            if (!value || *value < 0 || *value > 255 || !gap_scroll) {
                if (error) {
                    *error =
                        "display.adaptive_hud_gap_sway must be from 0 through "
                        "255 and needs display.adaptive_hud_gap_scroll_x";
                }
                return false;
            }
            options->adaptive_hud_gap_sway = static_cast<int16_t>(*value);
        }
        if (options->adaptive_supported != NDS_ADAPTIVE_NONE &&
            options->expected_rom_sha1.empty()) {
            if (error) {
                *error =
                    "display.adaptive_capability requires an exact game.sha1";
            }
            return false;
        }
        // display.automatic_quality is retired. Configurations written by
        // older launchers may still carry it; it is ignored, not rejected.
        if (const auto value =
                (*display)["supersampling"].value<int64_t>()) {
            if (!nds_parse_supersampling(std::to_string(*value),
                                         &options->supersampling)) {
                if (error) *error = "display.supersampling must be 1..4";
                return false;
            }
        }
        if (const auto value =
                (*display)["antialiasing"].value<int64_t>()) {
            if (!nds_parse_antialiasing(std::to_string(*value),
                                        &options->antialiasing)) {
                if (error) {
                    *error = "display.antialiasing must be 0, 2, 4, or 8";
                }
                return false;
            }
        }
        if (const auto value =
                (*display)["texture_upscale"].value<int64_t>()) {
            if (!nds_parse_texture_upscale(std::to_string(*value),
                                           &options->texture_upscale)) {
                if (error) *error = "display.texture_upscale must be 1, 2, or 4";
                return false;
            }
        }
        if (const auto value =
                (*display)["frame_interpolation"].value<std::string>()) {
            if (!nds_parse_frame_interpolation(
                    *value, &options->frame_interpolation)) {
                if (error) {
                    *error = "display.frame_interpolation must be off or blend";
                }
                return false;
            }
        }
        if (const auto value =
                (*display)["internal_resolution"].value<int64_t>()) {
            if (!nds_parse_internal_resolution(
                    std::to_string(*value), &options->internal_resolution)) {
                if (error) {
                    *error = "display.internal_resolution must be 1..12";
                }
                return false;
            }
        }
    }

    if (const toml::table* cartridge = root["cartridge"].as_table()) {
        if (const auto value =
                (*cartridge)["save_type"].value<std::string>()) {
            if (!nds_parse_cartridge_save_type(
                    *value, &options->cartridge_save.type)) {
                if (error) {
                    *error =
                        "cartridge.save_type must be none, eeprom-tiny, "
                        "eeprom, or flash";
                }
                return false;
            }
        }
        if (const auto value = (*cartridge)["save_size"].value<int64_t>()) {
            if (*value < 0 || *value > (64ll * 1024ll * 1024ll)) {
                if (error) {
                    *error =
                        "cartridge.save_size must be between 0 and 67108864";
                }
                return false;
            }
            options->cartridge_save.size = static_cast<uint32_t>(*value);
        }
        const uint32_t size = options->cartridge_save.size;
        const bool power_of_two = size != 0u && (size & (size - 1u)) == 0u;
        if (options->cartridge_save.type == NdsCartridgeSaveType::None) {
            if (size != 0u) {
                if (error) {
                    *error =
                        "cartridge.save_size must be 0 when save_type is none";
                }
                return false;
            }
        } else if (!power_of_two) {
            if (error) {
                *error =
                    "cartridge.save_size must be a nonzero power of two";
            }
            return false;
        } else if (options->cartridge_save.type ==
                       NdsCartridgeSaveType::EepromTiny &&
                   size != 512u) {
            if (error) {
                *error =
                    "cartridge.save_size must be 512 for eeprom-tiny";
            }
            return false;
        }
    }

    if (const toml::table* network = root["network"].as_table()) {
        if (const auto value = (*network)["enabled"].value<bool>()) {
            options->network.enabled = *value;
        }
        if (const auto value = (*network)["backend"].value<std::string>()) {
            if (!nds_parse_network_backend(*value, &options->network.backend)) {
                if (error) *error = "network.backend must be slirp, replay, or pcap";
                return false;
            }
        }
        if (const auto value = (*network)["pcap_adapter"].value<std::string>()) {
            options->network.pcap_adapter = *value;
        }
        // Wiimmfi M8: capture/replay knobs, TOML mirror of the
        // --net-capture-* CLI flags (see frontend.h's NdsNetworkOptions).
        if (const toml::table* capture = (*network)["capture"].as_table()) {
            if (const auto value = (*capture)["out"].value<std::string>()) {
                options->network.capture_out = *value;
            }
            if (const auto value = (*capture)["in"].value<std::string>()) {
                options->network.capture_in = *value;
            }
            if (const auto value = (*capture)["raw"].value<bool>()) {
                options->network.capture_raw = *value;
            }
            if (const auto value = (*capture)["no_pcap"].value<bool>()) {
                options->network.capture_no_pcap = *value;
            }
            if (const auto value = (*capture)["scenario"].value<std::string>()) {
                options->network.capture_scenario = *value;
            }
        }
        if (const toml::table* wfc = (*network)["wfc"].as_table()) {
            if (const auto value = (*wfc)["enabled"].value<bool>()) {
                options->network.wfc_enabled = *value;
            }
            if (const auto value = (*wfc)["provider"].value<std::string>()) {
                options->network.wfc_provider.name = *value;
            }
            if (const auto value =
                    (*wfc)["clear_crt_errno_addr"].value<int64_t>()) {
                if (*value < 0 || *value > 0xFFFFFFFFll) {
                    if (error) {
                        *error = "network.wfc.clear_crt_errno_addr must be "
                                 "a 32-bit guest address";
                    }
                    return false;
                }
                options->network.wfc_clear_crt_errno_addr =
                    static_cast<uint32_t>(*value);
            }
            if (const auto value = (*wfc)["dns_server"].value<std::string>()) {
                uint32_t probe = 0;
                if (!nds_parse_ipv4(*value, &probe)) {
                    if (error) {
                        *error =
                            "network.wfc.dns_server must be a dotted-quad "
                            "IPv4 address";
                    }
                    return false;
                }
                options->network.wfc_provider.dns_server = *value;
            }
        }
    }
    if (const toml::table* local =
            root["local_wireless"].as_table()) {
        if (const auto value = (*local)["enabled"].value<bool>()) {
            options->local_wireless.enabled = *value;
        }
        if (const auto value = (*local)["base_port"].value<int64_t>()) {
            if (!nds_parse_local_wireless_base_port(
                    std::to_string(*value),
                    &options->local_wireless.base_port)) {
                if (error) {
                    *error =
                        "local_wireless.base_port must be 1024..65520";
                }
                return false;
            }
        }
    }

    if (const toml::table* controls = root["controls"].as_table()) {
        if (const toml::table* virtual_stylus =
                (*controls)["virtual_stylus"].as_table()) {
            if (const auto value =
                    (*virtual_stylus)["enabled"].value<bool>()) {
                options->virtual_stylus.enabled = *value;
            }
            if (const auto value =
                    (*virtual_stylus)["sensitivity"].value<int64_t>()) {
                if (!nds_parse_mouse_sensitivity(
                        std::to_string(*value),
                        &options->virtual_stylus.sensitivity)) {
                    if (error) {
                        *error =
                            "controls.virtual_stylus.sensitivity "
                            "must be 10..400";
                    }
                    return false;
                }
            }
            if (const auto value =
                    (*virtual_stylus)["pad_sensitivity"].value<int64_t>()) {
                if (!nds_parse_mouse_sensitivity(
                        std::to_string(*value),
                        &options->virtual_stylus.pad_sensitivity)) {
                    if (error) {
                        *error =
                            "controls.virtual_stylus.pad_sensitivity "
                            "must be 10..400";
                    }
                    return false;
                }
            }
            if (const auto value =
                    (*virtual_stylus)["binding"].value<std::string>()) {
                if (!nds_set_virtual_stylus_binding(
                        &options->virtual_stylus.binding, *value)) {
                    if (error) {
                        *error =
                            "controls.virtual_stylus.binding is too long";
                    }
                    return false;
                }
            }
            if (const auto value =
                    (*virtual_stylus)["tap_binding"].value<std::string>()) {
                if (!nds_set_virtual_stylus_binding(
                        &options->virtual_stylus.tap_binding, *value)) {
                    if (error) {
                        *error =
                            "controls.virtual_stylus.tap_binding is too long";
                    }
                    return false;
                }
            }
            if (const auto value =
                    (*virtual_stylus)["pad_hold_binding"].value<std::string>()) {
                if (!nds_set_virtual_stylus_binding(
                        &options->virtual_stylus.pad_hold_binding, *value)) {
                    if (error) {
                        *error =
                            "controls.virtual_stylus.pad_hold_binding "
                            "is too long";
                    }
                    return false;
                }
            }
            if (const auto value =
                    (*virtual_stylus)["pad_tap_binding"].value<std::string>()) {
                if (!nds_set_virtual_stylus_binding(
                        &options->virtual_stylus.pad_tap_binding, *value)) {
                    if (error) {
                        *error =
                            "controls.virtual_stylus.pad_tap_binding "
                            "is too long";
                    }
                    return false;
                }
            }
        }
        if (const toml::table* prime = (*controls)["prime"].as_table()) {
            if (const auto value = (*prime)["enabled"].value<bool>()) {
                options->mph_prime_controls = *value;
            }
            if (const auto value =
                    (*prime)["unified_window_focus"].value<bool>()) {
                options->mph_prime_unified_window_focus = *value;
            }
            if (const auto value =
                    (*prime)["virtual_stylus_sensitivity"].value<int64_t>()) {
                if (!nds_parse_mouse_sensitivity(std::to_string(*value),
                                                 &options->mph_virtual_stylus_sensitivity)) {
                    if (error) {
                        *error =
                            "controls.prime.virtual_stylus_sensitivity "
                            "must be 10..400";
                    }
                    return false;
                }
            }
            if (const auto value =
                    (*prime)["pad_aim_sensitivity"].value<int64_t>()) {
                if (!nds_parse_mouse_sensitivity(std::to_string(*value),
                                                 &options->mph_pad_aim_sensitivity)) {
                    if (error) {
                        *error =
                            "controls.prime.pad_aim_sensitivity "
                            "must be 10..400";
                    }
                    return false;
                }
            }
            if (const toml::table* bindings = (*prime)["bindings"].as_table()) {
                for (const auto& item : *bindings) {
                    const auto value = item.second.value<std::string>();
                    if (!value) continue;
                    if (!nds_set_mph_prime_binding(
                            options, std::string(item.first.str()), *value)) {
                        if (error) {
                            *error =
                                "controls.prime.bindings contains an "
                                "unknown binding name or too-long value";
                        }
                        return false;
                    }
                }
            }
            if (const toml::table* pad_bindings =
                    (*prime)["pad_bindings"].as_table()) {
                for (const auto& item : *pad_bindings) {
                    const auto value = item.second.value<std::string>();
                    if (!value) continue;
                    if (!nds_set_mph_prime_pad_binding(
                            options, std::string(item.first.str()), *value)) {
                        if (error) {
                            *error =
                                "controls.prime.pad_bindings contains an "
                                "unknown binding name or too-long value";
                        }
                        return false;
                    }
                }
            }
        }
    }
    return true;
}
