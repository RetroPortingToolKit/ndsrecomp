// discover.cpp — nds_recompile --discover and --emit-functions: find the
// functions of a whole title, and write them as C.
//
// The programs of a title are discovered together, one CPU at a time. This file
// turns their configs and images into the programs that the shared library
// works on; the rules for finding functions are all in the library.
//
// Each program starts from what its config or the hardware says:
//   main program   its entry point (entry_pc)
//   overlay        its static initializer table ([overlay] in the config)
//   BIOS           the exception vectors
//   startup copy   nothing: the code that made the copy also calls it
// An image without [overlay] that is not at a BIOS address counts as a main
// program. Its entry_pc is always taken as a known entry, also when the config is
// made from a capture and the address comes from there. The entry points it lists
// ([[entry_point]]) can come from captures and play sessions as well. They are left
// out unless --config-entries asks for them.
//
// --programs names a file with more programs, for a cartridge with many overlays.
// A program that is given twice, or that is also a startup copy of another one, is
// one program with the entries of both. Two at one address would be alternatives
// like overlays, and a call there would prove nothing.
//
// --emit-functions writes one C function for each guest function, with their
// tables, into a directory. --longest-path bounds the instructions between two
// places where a function can stop and be entered; with 1 it can at nearly every
// instruction. An instruction costs one cycle; with --nds-timing it costs what
// function_provider.cpp of the runner expects (function_cost.h).
//
// The shared core's tools/check_functions.py compares the functions with its
// interpreter. It takes them as they are when an instruction costs one cycle, and
// with its --cost it emits them again with another cost before it compares.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "config.h"
#include "discovery.h"
#include "emitter.h"
#include "function_cost.h"
#include "programs.h"
#include "reloc_scan.h"
#include "toml.hpp"

using namespace ndsrecomp;

namespace {

int usage() {
    std::fprintf(stderr,
        "usage: nds_recompile [--discover <map.json>] [--emit-functions <directory>] [--longest-path <instructions>] [--nds-timing] [--prefix <name>] [--armv4t] [--config-entries] "
        "--program <config> <image> [--program <config> <image> ...] [--programs <list>]\n");
    return 2;
}

bool add_program(const std::string& config_path, const std::string& image_path, bool config_entries,
                 std::vector<arm_function::Program>& programs) {
    Config cfg;
    if (!load_config(config_path, cfg)) return false;
    std::ifstream file(image_path, std::ios::binary);
    if (!file) { std::fprintf(stderr, "cannot read %s\n", image_path.c_str()); return false; }
    arm_function::Program program;
    program.name = cfg.program.id;
    program.base = cfg.program.load_address;
    program.bytes.assign(std::istreambuf_iterator<char>(file), {});
    if (!verify_identity(cfg, program.bytes.data(), program.bytes.size())) return false;
    const auto word = [&](uint32_t at) {
        const uint8_t* p = program.bytes.data() + (at - program.base);
        return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    };
    const auto inside = [&](uint32_t at, uint32_t n) {
        return at >= program.base && uint64_t(at - program.base) + n <= program.bytes.size();
    };

    const toml::table table = toml::parse_file(config_path);
    std::vector<arm_function::Program> copies;
    if (const auto* overlay = table["overlay"].as_table()) {
        const auto start = uint32_t((*overlay)["static_init_start"].value_or(int64_t(0)));
        const auto end = uint32_t((*overlay)["static_init_end"].value_or(int64_t(0)));
        for (uint32_t at = start; at < end && inside(at, 4); at += 4)
            if (const uint32_t entry = word(at)) program.roots.push_back(entry);
    } else if (program.base == 0 || program.base == 0xffff0000u) {
        for (uint32_t vector = 0; vector < 0x20; vector += 4)
            if (vector != 0x14) program.roots.push_back(program.base + vector);
    } else {
        program.roots.push_back(cfg.program.entry_pc);
        for (const RelocCopy& copy : scan_relocations(program.bytes.data(), program.bytes.size(), program.base,
                                                      cfg.program.entry_pc, nullptr, true)) {
            arm_function::Program part;
            char name[32];
            std::snprintf(name, sizeof name, "@%08X", copy.runtime_start);
            part.name = program.name + name;
            part.base = copy.runtime_start;
            const auto first = program.bytes.begin() + (copy.source_start - program.base);
            part.bytes.assign(first, first + copy.size);
            program.elsewhere.push_back({copy.source_start, copy.source_start + copy.size});
            copies.push_back(std::move(part));
        }
    }
    if (config_entries)
        for (const auto& entry : cfg.extra_funcs)
            program.roots.push_back(entry.addr | uint32_t(entry.mode == CpuMode::Thumb));
    programs.push_back(std::move(program));
    for (auto& part : copies) programs.push_back(std::move(part));
    return true;
}

// Lines with a config and an image by turns, relative to the file they are in.
bool read_list(const std::filesystem::path& path, std::vector<std::pair<std::string, std::string>>& inputs) {
    std::ifstream file(path);
    if (!file) { std::fprintf(stderr, "cannot read %s\n", path.string().c_str()); return false; }
    std::vector<std::string> names;
    for (std::string line; std::getline(file, line);) names.push_back((path.parent_path() / line).string());
    if (names.size() % 2) { std::fprintf(stderr, "a config without an image in %s\n", path.string().c_str()); return false; }
    for (size_t k = 0; k < names.size(); k += 2) inputs.push_back({names[k], names[k + 1]});
    return true;
}

// The same bytes at the same address are the same code.
void merge_same(std::vector<arm_function::Program>& programs) {
    std::vector<arm_function::Program> kept;
    for (auto& program : programs) {
        const auto same = std::find_if(kept.begin(), kept.end(), [&](const auto& k) {
            return k.base == program.base && k.bytes == program.bytes;
        });
        if (same == kept.end()) { kept.push_back(std::move(program)); continue; }
        const auto add = [](auto& to, const auto& from) {
            for (const auto& x : from)
                if (std::find(to.begin(), to.end(), x) == to.end()) to.push_back(x);
        };
        add(same->roots, program.roots);
        add(same->elsewhere, program.elsewhere);
    }
    programs = std::move(kept);
}

}  // namespace

int discover_main(int argc, char** argv) {
    std::string out, functions;
    arm_function::EmitOptions options;
    const NdsFunctionCost nds_cost;
    std::vector<std::pair<std::string, std::string>> inputs;
    auto arch = arm_function::Arch::V5TE;
    bool config_entries = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--discover" && i + 1 < argc) out = argv[++i];
        else if (a == "--emit-functions" && i + 1 < argc) functions = argv[++i];
        else if (a == "--longest-path" && i + 1 < argc) options.longest_path = unsigned(std::strtoul(argv[++i], nullptr, 0));
        else if (a == "--nds-timing") options.cost = &nds_cost;
        else if (a == "--prefix" && i + 1 < argc) options.prefix = argv[++i];
        else if (a == "--armv4t") arch = arm_function::Arch::V4T;
        else if (a == "--config-entries") config_entries = true;
        else if (a == "--program" && i + 2 < argc) { inputs.push_back({argv[i + 1], argv[i + 2]}); i += 2; }
        else if (a == "--programs" && i + 1 < argc) { if (!read_list(argv[++i], inputs)) return 1; }
        else return usage();
    }
    if ((out.empty() && functions.empty()) || inputs.empty() || !options.longest_path) return usage();
    std::vector<arm_function::Program> programs;
    for (const auto& [config, image] : inputs)
        if (!add_program(config, image, config_entries, programs)) return 1;
    merge_same(programs);
    const auto maps = arm_function::discover(arch, programs);
    if (!out.empty()) {
        std::ofstream file(out, std::ios::binary);
        arm_function::write_map(file, arch, maps);
        file.close();
        if (!file) { std::fprintf(stderr, "cannot write %s\n", out.c_str()); return 1; }
    }
    for (const auto& map : maps)
        std::printf("[discover] %s: %zu functions; guesses tried %u, refused %u, withdrawn %u; conflicts %zu\n",
                    map.name.c_str(), map.functions.size(), map.tried, map.refused, map.withdrawn, map.conflicts.size());
    if (functions.empty()) return 0;
    try {
        const auto emission = arm_function::emit_functions(arch, programs, maps, options);
        arm_function::write_emission(functions, options.prefix, arch, programs, emission);
        for (const auto& s : emission.stats) {
            unsigned stepped = 0;
            for (const auto& [op, n] : s.stepped) stepped += n;
            std::printf("[functions] %s: %u functions, %u instructions, %u of them single steps; longest path %u\n",
                        s.name.c_str(), s.functions, s.instructions, stepped, s.longest_path);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    return 0;
}
