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
