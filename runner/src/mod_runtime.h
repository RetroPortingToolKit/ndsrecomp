#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Called before any guest execution. Original identity remains fixed while
// the loaded cartridge and mapped guest memory stay writable.
bool nds_mods_initialize(const std::filesystem::path& catalog,
                         const std::filesystem::path& original,
                         const std::vector<uint8_t>& image, std::string& error,
                         const char* input_id = nullptr);
bool nds_mods_activate(std::string& error);
const uint8_t* nds_mods_identity();
using NdsModHook = bool (*)(bool commit);
bool nds_mods_register_hook(const char* id, NdsModHook callback);
// A trusted plugin that an enabled package feature may name. Register it
// before nds_mods_initialize. `reset` (optional) runs at the start of every
// nds_mods_activate; `callback` runs after it, and only when a committed
// feature names this id.
using NdsModPlugin = void (*)();
bool nds_mods_register_plugin(const char* id, NdsModPlugin callback,
                              NdsModPlugin reset = nullptr);
// Inside a plugin callback only: the installed path of one file of the package
// that named the plugin. False outside a callback or when the file is absent.
bool nds_mods_plugin_asset(const char* relative, char* out, unsigned capacity);
// The game id the catalog is bound to. Empty before nds_mods_initialize.
const char* nds_mods_game_id();
