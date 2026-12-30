// nds_remix_mod.cpp -- the only way a Visual Remix is switched on: an enabled
// mod package whose feature names the trusted plugin "ndsrecomp.visual_remix".
#include "nds_remix.h"

#include "mod_runtime.h"

#include <cstddef>
#include <cstdio>
#include <string>

namespace nds_remix {
namespace {

bool g_network_session = false;

// Runs at the start of every activation round, so a package that is no longer
// selected leaves nothing behind.
void mod_reset() { shutdown(); }

// Invoked by the mod runtime only when an enabled feature of the committed
// plan names kPluginId.
void mod_activate() {
    if (g_network_session) {
        // Peers must see the same machine. A remix never runs in a session
        // that talks to another console or to a server.
        std::fprintf(stderr, "[nds_remix] Visual Remix is off in network sessions. "
                             "Running normally.\n");
        return;
    }
    // Every installed package has its manifest at the package root.
    char manifest[4096] = {0};
    if (!nds_mods_plugin_asset("manifest.toml", manifest, sizeof(manifest))) {
        std::fprintf(stderr, "[nds_remix] package disabled: cannot resolve the package root\n");
        return;
    }
    // The path is UTF-8 text from the mod runtime; cut the file name off as text.
    std::string root = manifest;
    const std::size_t slash = root.find_last_of("/\\");
    if (slash == std::string::npos) {
        std::fprintf(stderr, "[nds_remix] package disabled: cannot resolve the package root\n");
        return;
    }
    root.resize(slash);
    const char* game_id = nds_mods_game_id();
    (void)activate_package(game_id, game_id, root.c_str(), nullptr, 0);
}

}  // namespace

void register_mod_plugin(bool network_session) {
    g_network_session = network_session;
    static bool registered = false;
    if (registered) return;
    registered = true;
    (void)nds_mods_register_plugin(kPluginId, mod_activate, mod_reset);
}

}  // namespace nds_remix
