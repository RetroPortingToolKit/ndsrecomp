#include "frontend.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

bool require(bool condition) {
    return condition;
}

bool set_fullscreen_environment(const char* value) {
#if defined(_WIN32)
    return _putenv_s("NDS_FULLSCREEN", value ? value : "") == 0;
#else
    return value ? setenv("NDS_FULLSCREEN", value, 1) == 0
                 : unsetenv("NDS_FULLSCREEN") == 0;
#endif
}

}  // namespace

int main() {
    NdsScreenLayout pip{};NdsPipCorner corner{};NdsPipMainScreen main_screen{};NdsPipInset inset{};
    if (!require(nds_parse_screen_layout("picture-in-picture",&pip) && pip==NdsScreenLayout::PictureInPicture) ||
        !require(nds_parse_pip_corner("bottom-right",&corner) && corner==NdsPipCorner::BottomRight) ||
        !require(!nds_parse_pip_corner("middle",&corner)) ||
        !require(nds_parse_pip_inset("beside",&inset) && inset==NdsPipInset::Beside && !nds_parse_pip_inset("wide",&inset)) ||
        !require(nds_parse_pip_main_screen("bottom",&main_screen) && main_screen==NdsPipMainScreen::Bottom))return 130;
    NdsFrontendOptions capabilities;
    if(!require(nds_pip_swap_allowed(capabilities)))return 131;
    for(const char* rom:{"691e00d9a5dd80b04f80cc7559503e8b06848785","90164d1ac127ee5f9815ea4ae7de798c7b5fc629"}) {
        capabilities.savestate_rom_sha1=rom;
        if(!require(!nds_pip_swap_allowed(capabilities)))return 132;
    }
    capabilities.savestate_rom_sha1.clear();capabilities.pip_allow_swap=false;
    if(!require(!nds_pip_swap_allowed(capabilities)))return 133;
    uint8_t high_internal = 1;
    if (!require(nds_parse_internal_resolution("12", &high_internal)) ||
        !require(high_internal == 12) ||
        !require(!nds_parse_internal_resolution("13", &high_internal)) ||
        !require(!nds_parse_internal_resolution("0", &high_internal)))
        return 129;
    NdsScreenLayout layout = NdsScreenLayout::Stacked;
    if (!require(nds_parse_screen_layout("separate", &layout)) ||
        !require(layout == NdsScreenLayout::Separate) ||
        !require(nds_parse_screen_layout("combined", &layout)) ||
        !require(layout == NdsScreenLayout::Stacked) ||
        !require(!nds_parse_screen_layout("sideways", &layout)))
        return 1;

    NdsFullscreenMode fullscreen = NdsFullscreenMode::Off;
    if (!require(nds_parse_fullscreen_mode("off", &fullscreen)) ||
        !require(fullscreen == NdsFullscreenMode::Off) ||
        !require(nds_parse_fullscreen_mode("Borderless", &fullscreen)) ||
        !require(fullscreen == NdsFullscreenMode::Borderless) ||
        !require(nds_parse_fullscreen_mode("exclusive", &fullscreen)) ||
        !require(fullscreen == NdsFullscreenMode::Exclusive) ||
        !require(!nds_parse_fullscreen_mode("windowed", &fullscreen)))
        return 18;

    uint8_t adaptive = NDS_ADAPTIVE_NONE;
    if (!require(nds_parse_adaptive_screens("top", &adaptive)) ||
        !require(adaptive == NDS_ADAPTIVE_TOP) ||
        !require(nds_parse_adaptive_screens("BOTH", &adaptive)) ||
        !require(adaptive == NDS_ADAPTIVE_BOTH) ||
        !require(!nds_parse_adaptive_screens("automatic", &adaptive)))
        return 2;

    uint8_t quality = 0;
    if (!require(nds_parse_supersampling("4", &quality)) ||
        !require(quality == 4) ||
        !require(!nds_parse_supersampling("0", &quality)) ||
        !require(nds_parse_antialiasing("8", &quality)) ||
        !require(quality == 8) ||
        !require(!nds_parse_antialiasing("3", &quality)))
        return 3;

    bool toggle = false;
    uint16_t mouse_value = 0;
    uint16_t local_wireless_port = 0;
    if (!require(nds_parse_on_off("on", &toggle)) || !require(toggle) ||
        !require(nds_parse_on_off("false", &toggle)) || require(toggle) ||
        !require(!nds_parse_on_off("maybe", &toggle)) ||
        !require(nds_parse_mouse_sensitivity("125", &mouse_value)) ||
        !require(mouse_value == 125) ||
        !require(!nds_parse_mouse_sensitivity("9", &mouse_value)) ||
        !require(!nds_parse_mouse_sensitivity("401", &mouse_value)) ||
        !require(nds_parse_mouse_fire_key("L", &mouse_value)) ||
        !require(mouse_value == (1u << 9)) ||
        !require(nds_parse_mouse_fire_key("none", &mouse_value)) ||
        !require(mouse_value == 0) ||
        !require(!nds_parse_mouse_fire_key("start", &mouse_value)) ||
        !require(nds_parse_local_wireless_base_port(
            "26710", &local_wireless_port)) ||
        !require(local_wireless_port == 26710) ||
        !require(!nds_parse_local_wireless_base_port(
            "1023", &local_wireless_port)) ||
        !require(!nds_parse_local_wireless_base_port(
            "65521", &local_wireless_port)))
        return 13;

    NdsStartupMode startup = NdsStartupMode::Preserve;
    if (!require(nds_parse_startup_mode("automatic", &startup)) ||
        !require(startup == NdsStartupMode::Automatic) ||
        !require(nds_parse_startup_mode("menu", &startup)) ||
        !require(startup == NdsStartupMode::Manual) ||
        !require(nds_parse_startup_mode("firmware", &startup)) ||
        !require(startup == NdsStartupMode::Preserve) ||
        !require(!nds_parse_startup_mode("fast", &startup)))
        return 4;

    {
        NdsFrontendOptions defaults{};
        if (!require(defaults.mph_virtual_stylus_sensitivity == 20) ||
            !require(defaults.mph_pad_bindings.ui_left == "None") ||
            !require(defaults.mph_pad_bindings.ui_right == "None") ||
            !require(defaults.mph_pad_bindings.virtual_stylus == "Pad L3") ||
            !require(defaults.virtual_stylus.enabled) ||
            !require(defaults.virtual_stylus.binding == "Tab") ||
            !require(defaults.virtual_stylus.tap_binding == "None") ||
            !require(defaults.virtual_stylus.pad_hold_binding == "Pad LT") ||
            !require(defaults.virtual_stylus.pad_tap_binding == "Pad A") ||
            !require(defaults.virtual_stylus.sensitivity == 20) ||
            !require(defaults.virtual_stylus.pad_sensitivity == 100) ||
            !require(defaults.fullscreen == NdsFullscreenMode::Off))
            return 17;
    }

    NdsCartridgeSaveType save_type = NdsCartridgeSaveType::Eeprom;
    if (!require(nds_parse_cartridge_save_type("flash", &save_type)) ||
        !require(save_type == NdsCartridgeSaveType::Flash) ||
        !require(nds_parse_cartridge_save_type("eeprom-tiny", &save_type)) ||
        !require(save_type == NdsCartridgeSaveType::EepromTiny) ||
        !require(!nds_parse_cartridge_save_type("sram", &save_type)))
        return 5;

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        "ndsrecomp_frontend_config_test.toml";
    {
        std::ofstream file(path);
        file << "[game]\n"
                "sha1 = \"90164d1ac127ee5f9815ea4ae7de798c7b5fc629\"\n"
                "[execution]\n"
                "arm9 = \"jit\"\n"
                "[system]\n"
                "startup_mode = \"automatic\"\n"
                "[display]\n"
                "screen_layout = \"separate\"\n"
                "screen_gap = true\n"
                "pip_corner = \"top-left\"\n"
                "pip_main_screen = \"bottom\"\n"
                "pip_allow_swap = false\n"
                "pip_inset = \"beside\"\n"
                "fullscreen = \"borderless\"\n"
                "adaptive_widescreen = \"top\"\n"
                "adaptive_capability = \"top\"\n"
                "adaptive_width = 448\n"
                "adaptive_skybox_fill = true\n"
                "adaptive_hud_anchor = true\n"
                "adaptive_hud_gap_fill = true\n"
                "adaptive_center_native = true\n"
                "adaptive_guest_culling = true\n"
                "adaptive_center_max_polygons = 64\n"
                "adaptive_hud_center_width = 128\n"
                "adaptive_hud_gap_source = [62, 193]\n"
                "adaptive_hud_gap_scroll_x = [-1, 0, 128, 128]\n"
                "adaptive_hud_gap_sway = 12\n"
                "supersampling = 3\n"
                "antialiasing = 4\n"
                "[cartridge]\n"
                "save_type = \"flash\"\n"
                "save_size = 262144\n"
                "[local_wireless]\n"
                "enabled = true\n"
                "base_port = 27000\n"
                "[controls.virtual_stylus]\n"
                "enabled = false\n"
                "sensitivity = 125\n"
                "pad_sensitivity = 150\n"
                "binding = \"Left Shift\"\n"
                "tap_binding = \"F\"\n"
                "pad_hold_binding = \"Pad LB\"\n"
                "pad_tap_binding = \"Pad X\"\n"
                "[controls.prime]\n"
                "enabled = true\n"
                "unified_window_focus = true\n"
                "virtual_stylus_sensitivity = 125\n"
                "[controls.prime.bindings]\n"
                "move-forward = \"Up\"\n"
                "shoot = \"Mouse Left\"\n";
    }
    NdsFrontendOptions options{};
    std::string error;
    if (!require(nds_load_frontend_config(path.string(), &options, &error)) ||
        !require(options.expected_rom_sha1 ==
                 "90164d1ac127ee5f9815ea4ae7de798c7b5fc629") ||
        !require(options.legacy_arm9) ||
        !require(options.screen_layout == NdsScreenLayout::Separate) ||
        // Only stacked screens have a gap, and only when it is asked for.
        !require(options.screen_gap && options.gap_lines() == 0) ||
        !require(options.pip_corner==NdsPipCorner::TopLeft && options.pip_main_screen==NdsPipMainScreen::Bottom && !options.pip_allow_swap && options.pip_inset==NdsPipInset::Beside) ||
        !require(options.fullscreen == NdsFullscreenMode::Borderless) ||
        !require(options.startup_mode == NdsStartupMode::Automatic) ||
        !require(options.adaptive_screens == NDS_ADAPTIVE_TOP) ||
        !require(options.adaptive_supported == NDS_ADAPTIVE_TOP) ||
        !require(options.adaptive_max_width[0] == 448) ||
        !require(options.adaptive_max_width[1] == 256) ||
        !require(options.adaptive_skybox_fill) ||
        !require(options.adaptive_hud_anchor) ||
        !require(options.adaptive_hud_gap_fill) ||
        !require(options.adaptive_center_native) ||
        !require(options.adaptive_guest_culling) ||
        !require(options.adaptive_center_max_polygons == 64) ||
        !require(options.adaptive_hud_center_width == 128) ||
        !require(options.adaptive_hud_gap_source[0] == 62 &&
                 options.adaptive_hud_gap_source[1] == 193) ||
        !require(options.adaptive_hud_gap_scroll_x[0] == -1 &&
                 options.adaptive_hud_gap_scroll_x[1] == 0 &&
                 options.adaptive_hud_gap_scroll_x[2] == 128 &&
                 options.adaptive_hud_gap_scroll_x[3] == 128) ||
        !require(options.adaptive_hud_gap_sway == 12) ||
        !require(options.supersampling == 3) ||
        !require(options.antialiasing == 4) ||
        !require(options.cartridge_save.type ==
                 NdsCartridgeSaveType::Flash) ||
        !require(options.cartridge_save.size == 262144) ||
        !require(options.local_wireless.enabled) ||
        !require(options.local_wireless.base_port == 27000) ||
        !require(!options.virtual_stylus.enabled) ||
        !require(options.virtual_stylus.sensitivity == 125) ||
        !require(options.virtual_stylus.pad_sensitivity == 150) ||
        !require(options.virtual_stylus.binding == "Left Shift") ||
        !require(options.virtual_stylus.tap_binding == "F") ||
        !require(options.virtual_stylus.pad_hold_binding == "Pad LB") ||
        !require(options.virtual_stylus.pad_tap_binding == "Pad X") ||
        !require(options.mph_prime_controls) ||
        !require(options.mph_prime_unified_window_focus) ||
        !require(options.mph_virtual_stylus_sensitivity == 125) ||
        !require(options.mph_bindings.move_forward == "Up") ||
        !require(options.mph_bindings.shoot == "Mouse Left"))
        return 6;

    for (const char* text : {"[execution]\narm9 = \"static\"\n", "[execution]\narm9 = 1\n", "execution = \"jit\"\n"}) {
        std::ofstream(path) << text;
        options = {};
        if (!require(!nds_load_frontend_config(path.string(), &options, &error) && !options.legacy_arm9)) return 25;
    }
    std::ofstream(path) << "[execution]\narm9 = \"function-native\"\n";
    options = {};
    if (!require(nds_load_frontend_config(path.string(), &options, &error) && !options.legacy_arm9)) return 25;

    {
        std::ofstream file(path);
        file << "[network]\n"
                "enabled = true\n"
                "backend = \"pcap\"\n"
                "pcap_adapter = \"Ethernet\"\n";
    }
    options = {};
    if (!require(nds_load_frontend_config(path.string(), &options, &error)) ||
        !require(options.network.enabled) ||
        !require(options.network.backend == "pcap") ||
        !require(options.network.pcap_adapter == "Ethernet"))
        return 14;

    {
        std::ofstream file(path);
        file << "[display]\n"
                "screen_layout = \"invalid\"\n";
    }
    if (!require(
            !nds_load_frontend_config(path.string(), &options, &error)))
        return 7;

    {
        std::ofstream file(path);
        file << "[display]\n"
                "fullscreen = \"invalid\"\n";
    }
    options = {};
    if (!require(!nds_load_frontend_config(path.string(), &options, &error)))
        return 19;

    // Exercise the production source-application helper: TOML has already
    // populated options, then NDS_FULLSCREEN, then --fullscreen.
    {
        std::ofstream file(path);
        file << "[display]\n"
                "fullscreen = \"borderless\"\n";
    }
    options = {};
    NdsFullscreenOverrideError fullscreen_error =
        NdsFullscreenOverrideError::None;
    if (!require(nds_load_frontend_config(path.string(), &options, &error)) ||
        !require(options.fullscreen == NdsFullscreenMode::Borderless) ||
        !require(set_fullscreen_environment("exclusive")) ||
        !require(nds_apply_fullscreen_overrides(
            &options, "off", &fullscreen_error)) ||
        !require(fullscreen_error == NdsFullscreenOverrideError::None) ||
        !require(options.fullscreen == NdsFullscreenMode::Off))
        return 20;
    if (!require(set_fullscreen_environment(nullptr))) return 21;

    options = {};
    fullscreen_error = NdsFullscreenOverrideError::None;
    if (!require(nds_apply_fullscreen_overrides(
            &options, "", &fullscreen_error)) ||
        !require(options.fullscreen == NdsFullscreenMode::Off) ||
        !require(fullscreen_error == NdsFullscreenOverrideError::None))
        return 22;

    options = {};
    if (!require(set_fullscreen_environment("invalid")) ||
        !require(!nds_apply_fullscreen_overrides(
            &options, "", &fullscreen_error)) ||
        !require(fullscreen_error == NdsFullscreenOverrideError::Environment) ||
        !require(set_fullscreen_environment(nullptr)))
        return 23;

    options = {};
    if (!require(!nds_apply_fullscreen_overrides(
            &options, "invalid", &fullscreen_error)) ||
        !require(fullscreen_error == NdsFullscreenOverrideError::CommandLine))
        return 24;

    {
        std::ofstream file(path);
        file << "[cartridge]\n"
                "save_type = \"flash\"\n"
                "save_size = 1000\n";
    }
    if (!require(
            !nds_load_frontend_config(path.string(), &options, &error)))
        return 8;

    {
        std::ofstream file(path);
        file << "[game]\n"
                "sha1 = \"90164D1AC127EE5F9815EA4AE7DE798C7B5FC629\"\n";
    }
    if (!require(
            !nds_load_frontend_config(path.string(), &options, &error)))
        return 9;

    {
        std::ofstream file(path);
        file << "[display]\n"
                "adaptive_capability = \"top\"\n";
    }
    options = {};
    if (!require(
            !nds_load_frontend_config(path.string(), &options, &error)))
        return 10;

    {
        std::ofstream file(path);
        file << "[game]\n"
                "sha1 = \"90164d1ac127ee5f9815ea4ae7de798c7b5fc629\"\n"
                "[display]\n"
                "adaptive_capability = \"top\"\n"
                "adaptive_width = 447\n";
    }
    options = {};
    if (!require(
            !nds_load_frontend_config(path.string(), &options, &error)))
        return 11;
    {
        std::ofstream file(path);
        file << "[game]\n"
                "sha1 = \"90164d1ac127ee5f9815ea4ae7de798c7b5fc629\"\n"
                "[display]\n"
                "adaptive_capability = \"top\"\n"
                "adaptive_width = 320\n";
    }
    options = {};
    if (!require(
            nds_load_frontend_config(path.string(), &options, &error)))
        return 25;
    if (!require(options.adaptive_max_width[0] == 320))
        return 26;
    {
        uint16_t width = 0;
        if (!require(nds_parse_widescreen_width("342", &width) &&
                     width == 342))
            return 34;
        if (!require(nds_parse_widescreen_width("288", &width) && width == 288))
            return 34;
        if (!require(nds_parse_widescreen_width("448", &width) &&
                     width == 448))
            return 27;
        if (!require(!nds_parse_widescreen_width("255", &width)))
            return 28;
        if (!require(!nds_parse_widescreen_width("449", &width)))
            return 29;
        if (!require(!nds_parse_widescreen_width("341", &width)))
            return 30;
    }

    {
        std::ofstream file(path);
        file << "[display]\n"
                "adaptive_hud_center_width = 70\n";
    }
    options = {};
    if (!require(
            !nds_load_frontend_config(path.string(), &options, &error)))
        return 12;
    // Gap-fill source declarations: defaults when absent, and every malformed
    // or inconsistent declaration is rejected rather than silently ignored.
    {
        std::ofstream file(path);
        file << "[display]\n"
                "adaptive_hud_anchor = true\n"
                "adaptive_hud_gap_fill = true\n";
    }
    options = {};
    if (!require(nds_load_frontend_config(path.string(), &options, &error)) ||
        !require(options.adaptive_hud_gap_source[0] == -1 &&
                 options.adaptive_hud_gap_source[1] == -1) ||
        !require(options.adaptive_hud_gap_scroll_x[1] == -1))
        return 35;
    const char* const bad_gap[] = {
        // Source inside the centered band (default width 64: bands end at 96).
        "adaptive_hud_anchor = true\nadaptive_hud_gap_fill = true\n"
        "adaptive_hud_gap_source = [96, 193]\n",
        "adaptive_hud_anchor = true\nadaptive_hud_gap_fill = true\n"
        "adaptive_hud_center_width = 128\nadaptive_hud_gap_source = [62, 191]\n",
        // Wrong arity / type / range.
        "adaptive_hud_anchor = true\nadaptive_hud_gap_fill = true\n"
        "adaptive_hud_gap_source = [10]\n",
        "adaptive_hud_anchor = true\nadaptive_hud_gap_fill = true\n"
        "adaptive_hud_gap_source = [10, \"x\"]\n",
        "adaptive_hud_anchor = true\nadaptive_hud_gap_fill = true\n"
        "adaptive_hud_gap_source = [10, 256]\n",
        // Requires anchoring and gap fill.
        "adaptive_hud_anchor = true\nadaptive_hud_gap_source = [10, 250]\n",
        "adaptive_hud_gap_fill = true\nadaptive_hud_gap_source = [10, 250]\n",
        // Reference scroll needs a source and four values in -1..511.
        "adaptive_hud_anchor = true\nadaptive_hud_gap_fill = true\n"
        "adaptive_hud_gap_scroll_x = [-1, 0, 128, 128]\n",
        "adaptive_hud_anchor = true\nadaptive_hud_gap_fill = true\n"
        "adaptive_hud_gap_source = [10, 250]\nadaptive_hud_gap_scroll_x = [0, 128, 128]\n",
        "adaptive_hud_anchor = true\nadaptive_hud_gap_fill = true\n"
        "adaptive_hud_gap_source = [10, 250]\nadaptive_hud_gap_scroll_x = [0, 0, 512, 0]\n",
        "adaptive_hud_anchor = true\nadaptive_hud_gap_fill = true\n"
        "adaptive_hud_gap_source = [10, 250]\nadaptive_hud_gap_sway = 8\n",
        "adaptive_hud_anchor = true\nadaptive_hud_gap_fill = true\n"
        "adaptive_hud_gap_source = [10, 250]\nadaptive_hud_gap_scroll_x = [0, 0, 0, 0]\n"
        "adaptive_hud_gap_sway = 256\n",
    };
    for (const char* body : bad_gap) {
        {
            std::ofstream file(path);
            file << "[display]\n" << body;
        }
        options = {};
        error.clear();
        if (!require(!nds_load_frontend_config(path.string(), &options,
                                               &error)) ||
            !require(error.find("adaptive_hud_gap") != std::string::npos))
            return 36;
    }
    {
        std::ofstream file(path);
        file << "[display]\n"
                "adaptive_center_max_polygons = 2049\n";
    }
    options = {};
    if (!require(
            !nds_load_frontend_config(path.string(), &options, &error)))
        return 13;
    {
        std::ofstream file(path);
        file << "[controls.virtual_stylus]\n"
                "sensitivity = 401\n";
    }
    options = {};
    if (!require(
            !nds_load_frontend_config(path.string(), &options, &error)))
        return 31;

    {
        std::ofstream file(path);
        file << "[controls.virtual_stylus]\n"
                "pad_sensitivity = 9\n";
    }
    options = {};
    if (!require(
            !nds_load_frontend_config(path.string(), &options, &error)))
        return 32;

    {
        std::ofstream file(path);
        file << "[controls.prime]\n"
                "virtual_stylus_sensitivity = 401\n";
    }
    options = {};
    if (!require(
            !nds_load_frontend_config(path.string(), &options, &error)))
        return 15;

    {
        std::ofstream file(path);
        file << "[controls.prime.bindings]\n"
                "bad-action = \"W\"\n";
    }
    options = {};
    if (!require(
            !nds_load_frontend_config(path.string(), &options, &error)))
        return 16;
    // Automatic Quality is retired. A launcher configuration written by an
    // older build may still name it, in any value form; it must neither be
    // rejected nor change the player's selected quality.
    for (const char* legacy : {"automatic_quality = false\n",
                               "automatic_quality = true\n",
                               "automatic_quality = \"off\"\n"}) {
        {
            std::ofstream file(path);
            file << "[display]\n" << legacy
                 << "internal_resolution = 4\n"
                    "supersampling = 3\n";
        }
        options = {};
        if (!require(nds_load_frontend_config(path.string(), &options, &error)) ||
            !require(options.internal_resolution == 4 && options.supersampling == 3))
            return 150;
    }
    {
        std::ofstream file(path);
        file << "settings_version=12\nautomatic_quality=true\n"
                "widescreen_mode=off\ninternal_resolution=4\n"
                "supersampling=3\nrom_path=keep-this.nds\n"
                "mouse_sensitivity=25\n";
    }
    options.runtime_settings_path = path.string();
    options.relative_mouse_sensitivity = 137;
    // Nothing changed: the launcher-owned file is left byte-for-byte alone.
    if (!require(nds_save_runtime_settings(options, false))) return 153;
    {
        std::ifstream file(path);
        const std::string saved((std::istreambuf_iterator<char>(file)), {});
        if (!require(saved.find("mouse_sensitivity=25") != std::string::npos) ||
            !require(saved.find("automatic_quality=true") != std::string::npos))
            return 154;
    }
    // A real change rewrites only its own key, keeps unrelated title choices
    // and drops the retired automatic_quality key.
    if (!require(nds_save_runtime_settings(options, true))) return 155;
    {
        std::ifstream file(path);
        const std::string saved((std::istreambuf_iterator<char>(file)), {});
        for (const auto* preserved : {"settings_version=12", "widescreen_mode=off",
                                      "internal_resolution=4", "supersampling=3",
                                      "rom_path=keep-this.nds", "mouse_sensitivity=137"})
            if (!require(saved.find(preserved) != std::string::npos)) return 156;
        if (!require(saved.find("automatic_quality") == std::string::npos))
            return 157;
    }
    NdsFrontendOptions stacked;
    // Off, on at the first size, on at another, then outside both ends.
    if (!require(!stacked.screen_gap && stacked.screen_gap_size == 32 && stacked.gap_lines() == 0)) return 158;
    stacked.screen_gap = true;
    if (!require(stacked.gap_lines() == 32)) return 158;
    for (const auto& [word, lines] : {std::pair{"64", 64}, {"1", 1}, {"192", 192}, {"0", 1}, {"-5", 1},
                                      {"193", 192}, {"99999999999999999999", 192}}) {
        if (!require(nds_parse_screen_gap_size(word, &stacked.screen_gap_size)) ||
            !require(stacked.gap_lines() == lines))
            return 158;
    }
    for (const char* word : {"", "wide", "32x", " "})
        if (!require(!nds_parse_screen_gap_size(word, &stacked.screen_gap_size))) return 158;
    stacked.screen_gap = false;
    if (!require(stacked.gap_lines() == 0 && stacked.screen_gap_size == 192)) return 158;
    // The menu saves both, and only those.
    options.screen_gap = true;
    options.screen_gap_size = 48;
    options.relative_mouse_sensitivity = 99;
    for (int twice = 0; twice < 2; ++twice)
        if (!require(nds_save_runtime_settings(options, false, true)) ||
            !require(nds_runtime_setting(path.string(), "screen_gap") == "true") ||
            !require(nds_runtime_setting(path.string(), "screen_gap_size") == "48") ||
            !require(nds_runtime_setting(path.string(), "mouse_sensitivity") == "137") ||
            !require(nds_runtime_setting(path.string(), "missing").empty()))
            return 158;
    for (const auto& [text, lines] : {std::pair{"screen_gap = true", 32}, {"screen_gap_size = 64", 0},
                                      {"screen_gap = true\nscreen_gap_size = 64", 64},
                                      {"screen_gap = true\nscreen_gap_size = 500", 192},
                                      {"screen_gap = \"wide\"", -1}, {"screen_gap_size = true", -1}}) {
        std::ofstream(path, std::ios::trunc) << "[display]\n" << text << '\n';
        NdsFrontendOptions loaded{};
        if (!require(nds_load_frontend_config(path.string(), &loaded, &error) == (lines >= 0)) ||
            !require(lines < 0 || loaded.gap_lines() == lines))
            return 159;
    }
    std::filesystem::remove(path);
    return 0;
}
