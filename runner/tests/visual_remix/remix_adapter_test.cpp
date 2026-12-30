// Visual Remix adapter against a real recomp-remix-api implementation.
//   RRMX_TEST_CORE=0  public stub (what a default opted-in build links)
//   RRMX_TEST_CORE=1  public sample core, plus the real mod runtime end to end
//   RRMX_TEST_CORE=2  a core supplied through RECOMP_REMIX_CORE_DIR
#include "nds_remix.h"

#include "recomp_remix_api.h"
#include "remix_test_support.h"

#if RRMX_TEST_CORE == 1
#include "mod_runtime.h"
#include "recomp_mod.h"
#endif

#include <cstring>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace remix_test;

namespace {

const std::string kExamples = RRMX_TEST_EXAMPLES_DIR;
const std::string kSamplePack = kExamples + "/sample-remix-pack";
constexpr char kGameId[] = "example-game-us";
constexpr int kW = 256, kH = 192;

#if RRMX_TEST_CORE == 1
bool write_text(const fs::path& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text;
    return static_cast<bool>(file);
}

std::string hex(const uint8_t* bytes, std::size_t count) {
    constexpr char digits[] = "0123456789abcdef";
    std::string text;
    for (std::size_t i = 0; i < count; ++i) {
        text += digits[bytes[i] >> 4];
        text += digits[bytes[i] & 15];
    }
    return text;
}

// The whole route a player takes: a data-only package installed in the
// catalog, its feature switched on from the Mods page, then the runner's own
// mod runtime commits the catalog and activates the plugin.
void test_mod_runtime() {
    const fs::path mods = sandbox() / "mods";
    const fs::path package = mods / "packages" / "example.remix" / "1.0.0";
    const fs::path image_path = sandbox() / "test.nds";
    std::error_code ec;
    fs::create_directories(package, ec);
    CHECK(!ec);
    std::vector<uint8_t> image(0x400);
    for (std::size_t i = 0; i < image.size(); ++i) image[i] = uint8_t(i * 13u + 5u);
    {
        std::ofstream file(image_path, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
    }
    uint8_t digest[32] = {0};
    CHECK(rmod_sha256_bytes(image.data(), image.size(), digest));
    const std::string sha256 = hex(digest, sizeof(digest));
    CHECK(write_text(package / "manifest.toml",
        "format_version = 1\n"
        "id = \"example.remix\"\n"
        "version = \"1.0.0\"\n"
        "name = \"Example Remix\"\n"
        "author = \"ndsrecomp\"\n"
        "description = \"Data-only Visual Remix package.\"\n"
        "license = \"MIT\"\n"
        "resolver = \"declarative\"\n"
        "save_compatibility = \"shared\"\n\n"
        "[[target]]\n"
        "game_id = \"" + std::string(kGameId) + "\"\n"
        "rom_sha256 = \"" + sha256 + "\"\n\n"
        "[[feature]]\n"
        "id = \"visual-remix\"\n"
        "name = \"Visual Remix\"\n"
        "group = \"Display\"\n"
        "default_enabled = false\n\n"
        "[[plugin]]\n"
        "feature = \"visual-remix\"\n"
        "id = \"ndsrecomp.visual_remix\"\n"));
    fs::copy_file(fs::path(kSamplePack) / "remix.json", package / "remix.json", ec);
    CHECK(!ec);

    // What the launcher's Mods page does: its own catalog context knows the
    // plugin by name, flips the feature and saves the selection.
    const auto select = [&](bool enabled) {
        rmod_context* launcher = rmod_create();
        bool ok = launcher &&
            rmod_register_plugin(launcher, nds_remix::kPluginId, "", +[] {}) &&
            rmod_initialize(launcher, mods.string().c_str(), kGameId, sha256.c_str()) &&
            rmod_enable(launcher, "example.remix", "visual-remix", enabled ? 1 : 0) &&
            rmod_commit(launcher, image_path.string().c_str());
        if (!ok && launcher) std::cout << "launcher: " << rmod_error(launcher) << std::endl;
        if (launcher) rmod_destroy(launcher);
        return ok;
    };
    const auto start = [&](std::string& error) {
        return nds_mods_initialize(mods, image_path, image, error, kGameId);
    };
    const std::string log_before = stderr_text();
    std::string error;
    const auto picture = test_picture(kW, kH, 5);
    int w = 0, h = 0;

    // A runner that does not provide the plugin refuses an enabled remix
    // package before boot; it is never silently ignored.
    CHECK(select(true));
    CHECK(!start(error));
    CHECK(!error.empty());
    CHECK(!nds_remix::active());

    nds_remix::register_mod_plugin(false);
    nds_remix::register_mod_plugin(false);  // idempotent

    // Installed but not enabled (the default): nothing happens at all.
    CHECK(select(false));
    CHECK(start(error));
    CHECK(nds_mods_activate(error));
    CHECK(!nds_remix::active());
    CHECK(nds_remix::process(0, picture.data(), kW, kH, &w, &h) == nullptr);
    CHECK(std::string(nds_mods_game_id()) == kGameId);
    char path[1024] = "";
    CHECK(!nds_mods_plugin_asset("manifest.toml", path, sizeof(path)));  // only inside a callback
    CHECK(stderr_text() == log_before);

    // Enabled: both screens activate from the committed package's own root.
    CHECK(select(true));
    CHECK(start(error));
    CHECK(nds_mods_activate(error));
    CHECK(nds_remix::active());
    CHECK(nds_remix::process(0, picture.data(), kW, kH, &w, &h) != nullptr);
    CHECK(w == kW * 2 && h == kH * 2);  // the sample pack asks for hd_scale 2
    CHECK(nds_remix::process(1, picture.data(), kW, kH, &w, &h) != nullptr);
    CHECK(w == kW * 2 && h == kH * 2);
    // A machine reset activates the same plan again; the remix stays on.
    CHECK(nds_mods_activate(error));
    CHECK(nds_remix::active());
    CHECK(stderr_text() == log_before);

    // Disabled again: the next activation round clears it.
    CHECK(select(false));
    CHECK(start(error));
    CHECK(nds_mods_activate(error));
    CHECK(!nds_remix::active());
    CHECK(nds_remix::process(0, picture.data(), kW, kH, &w, &h) == nullptr);
    CHECK(stderr_text() == log_before);

    // A network session: the package is still accepted, the remix never runs.
    nds_remix::register_mod_plugin(true);
    CHECK(select(true));
    CHECK(start(error));
    CHECK(nds_mods_activate(error));
    CHECK(!nds_remix::active());
    CHECK(nds_remix::process(0, picture.data(), kW, kH, &w, &h) == nullptr);
    std::string log = stderr_text();
    CHECK(line_count(log) == line_count(log_before) + 1);
    CHECK(count_of(log, "[nds_remix] Visual Remix is off in network sessions. Running normally.\n") == 1);
    nds_remix::register_mod_plugin(false);

    // A package whose remix.json names another game passes the mod runtime's
    // own target check and is then refused by the remix core.
    CHECK(write_text(package / "remix.json",
        "{\"schema_version\": 1, \"name\": \"Wrong\", \"game_id\": \"another-game\", \"overrides\": []}\n"));
    CHECK(select(true));
    CHECK(start(error));
    CHECK(nds_mods_activate(error));
    CHECK(!nds_remix::active());
    log = stderr_text();
    CHECK(line_count(log) == line_count(log_before) + 2);
    CHECK(count_of(log, "[nds_remix] package disabled: ") ==
          count_of(log_before, "[nds_remix] package disabled: ") + 1);
    nds_remix::shutdown();
}
#endif

}  // namespace

int main() {
    if (!capture_stderr()) return 2;
    const auto picture = test_picture(kW, kH, 9);
    const std::vector<std::uint32_t> original = picture;
    int w = 9, h = 9;

    // Nothing enabled: one null check, no output, no log line, no core call.
    CHECK(!nds_remix::active());
    CHECK(nds_remix::process(0, picture.data(), kW, kH, &w, &h) == nullptr);
    CHECK(nds_remix::process(1, picture.data(), kW, kH, &w, &h) == nullptr);
    CHECK(w == 9 && h == 9);
    nds_remix::note_gpu_presenter();  // silent when idle
    nds_remix::shutdown();            // harmless when idle
    CHECK(stderr_text().empty());

    char version[64] = "untouched";
    char error[256] = "";

#if RRMX_TEST_CORE == 0
    // No core: the caller's version string comes back as the same pointer.
    const char* base = "1.2.3";
    CHECK(nds_remix::format_build_version(base, version, sizeof(version)) == base);
    CHECK(nds_remix::format_build_version(nullptr, version, sizeof(version)) == nullptr);
    CHECK(std::string(version) == "untouched");

    // A player enabled a remix package on a build without a core: one plain
    // notice, then the game runs normally.
    CHECK(nds_remix::activate_package(kGameId, "Example Game", kSamplePack.c_str(),
                                      error, sizeof(error)) == RRMX_STATUS_CORE_ABSENT);
    CHECK(error[0] != '\0');
    CHECK(!nds_remix::active());
    CHECK(nds_remix::process(0, picture.data(), kW, kH, &w, &h) == nullptr);
    CHECK(nds_remix::process(1, picture.data(), kW, kH, &w, &h) == nullptr);
    nds_remix::note_gpu_presenter();
    const std::string log = stderr_text();
    CHECK(count_of(log, "[nds_remix] ") == 1 && line_count(log) == 1);
    CHECK(count_of(log, "Running normally.") == 1);
#else
    RrmxBuildInfo info{};
    rrmx_api_get_build_info(&info);
    CHECK(info.core_present && info.version_tag && info.version_tag[0]);
    CHECK(std::string(nds_remix::format_build_version("1.2.3", version, sizeof(version))) ==
          std::string("1.2.3+") + info.version_tag);

    // Packages that must fail closed, each with exactly one log line.
    struct Bad {
        const char* game;
        std::string root;
    };
    const Bad bad[] = {
        {kGameId, kExamples + "/malformed-remix-pack/bad_json"},
        {kGameId, kExamples + "/malformed-remix-pack/bad_path"},
        {kGameId, kExamples + "/malformed-remix-pack/bad_version"},
        {kGameId, kExamples + "/no-such-pack"},
        {"another-game", kSamplePack},
    };
    std::size_t expected_lines = 0;
    for (const Bad& item : bad) {
        error[0] = '\0';
        const int status = nds_remix::activate_package(item.game, "Example Game", item.root.c_str(),
                                                       error, sizeof(error));
        CHECK(status != RRMX_STATUS_OK);
        CHECK(error[0] != '\0');
        CHECK(!nds_remix::active());
        CHECK(nds_remix::process(0, picture.data(), kW, kH, &w, &h) == nullptr);
        ++expected_lines;
        CHECK(line_count(stderr_text()) == expected_lines);
    }
    CHECK(nds_remix::activate_package(kGameId, "Example Game", nullptr, error, sizeof(error)) ==
          RRMX_STATUS_INVALID_ARGUMENT);
    CHECK(count_of(stderr_text(), "[nds_remix] ") == expected_lines);

    const int status = nds_remix::activate_package(kGameId, "Example Game", kSamplePack.c_str(),
                                                   error, sizeof(error));
#if RRMX_TEST_CORE == 2
    // A GPU core may find no usable device on a headless machine. That is a
    // plain notice, never a failure to run.
    if (status == RRMX_STATUS_PLATFORM_UNSUPPORTED) {
        CHECK(!nds_remix::active());
        CHECK(count_of(stderr_text(), "Running normally.") == 1);
        std::cout << "visual_remix_core_test: platform unsupported here, notice path checked"
                  << std::endl;
        return finish("visual_remix_core_test");
    }
#endif
    CHECK(status == RRMX_STATUS_OK);
    CHECK(nds_remix::active());
    if (nds_remix::active()) {
        for (int screen = 0; screen < nds_remix::kScreens; ++screen) {
            const std::uint32_t* out = nds_remix::process(screen, picture.data(), kW, kH, &w, &h);
            CHECK(out != nullptr);
            CHECK(w >= kW && h >= kH && w % kW == 0 && h % kH == 0 && w / kW == h / kH);
            CHECK(picture == original);  // the input picture is read-only
            bool opaque = out != nullptr;
            for (std::size_t i = 0; opaque && i < std::size_t(w) * std::size_t(h); ++i)
                opaque = (out[i] >> 24) == 0xffu;
            CHECK(opaque);
            // Same input, same output: presentation is repeatable.
            std::vector<std::uint32_t> first;
            if (out) first.assign(out, out + std::size_t(w) * std::size_t(h));
            int w2 = 0, h2 = 0;
            const std::uint32_t* again = nds_remix::process(screen, picture.data(), kW, kH, &w2, &h2);
            CHECK(again && w2 == w && h2 == h &&
                  std::memcmp(again, first.data(), first.size() * sizeof(std::uint32_t)) == 0);
        }
        // Other picture sizes (a widened LCD) pass through too.
        int w2 = 0, h2 = 0;
        const auto wide = test_picture(448, kH, 3);
        CHECK(nds_remix::process(0, wide.data(), 448, kH, &w2, &h2) != nullptr);
        CHECK(w2 >= 448 && h2 >= kH);
        // Refused input never reaches the core.
        CHECK(nds_remix::process(0, nullptr, kW, kH, &w2, &h2) == nullptr);
        CHECK(nds_remix::process(0, picture.data(), 0, kH, &w2, &h2) == nullptr);
        CHECK(nds_remix::process(0, picture.data(), kW, kH, nullptr, &h2) == nullptr);
        CHECK(nds_remix::process(2, picture.data(), kW, kH, &w2, &h2) == nullptr);
    }
    // Activating again replaces the previous contexts; shutdown is repeatable.
    CHECK(nds_remix::activate_package(kGameId, "Example Game", kSamplePack.c_str(), nullptr, 0) ==
          RRMX_STATUS_OK);
    nds_remix::shutdown();
    nds_remix::shutdown();
    CHECK(!nds_remix::active());
    CHECK(nds_remix::process(0, picture.data(), kW, kH, &w, &h) == nullptr);
    CHECK(line_count(stderr_text()) == expected_lines);
#endif

#if RRMX_TEST_CORE == 1
    test_mod_runtime();
#endif

#if RRMX_TEST_CORE == 0
    return finish("visual_remix_stub_test");
#elif RRMX_TEST_CORE == 1
    return finish("visual_remix_sample_test");
#else
    return finish("visual_remix_core_test");
#endif
}
