// emit.cpp -- writes the functions of the program in words.h as C, for
// function_provider_test: emit DIRECTORY.
//
// Twice: as titles have them, and with a place to stop at every instruction. The
// second kind must agree with the interpreter in everything, the first in all that
// does not depend on where exactly a slice ends.
#include "discovery.h"
#include "emitter.h"
#include "function_cost.h"
#include "programs.h"
#include "words.h"

#include <cstdio>
#include <cstring>
#include <exception>

namespace {
arm_function::Program program(const char* name, uint32_t base, std::vector<uint32_t> roots) {
    arm_function::Program p;
    p.name = name;
    p.base = base;
    p.roots = std::move(roots);
    return p;
}
template <size_t N> void put(arm_function::Program& p, uint32_t at, const uint32_t (&words)[N]) {
    if (p.bytes.size() < at - p.base + sizeof(words)) p.bytes.resize(at - p.base + sizeof(words));
    std::memcpy(p.bytes.data() + (at - p.base), words, sizeof(words));
}
}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        std::vector<arm_function::Program> programs{
            program("ram", k_ram_base, {k_start, k_thread_b, k_thread_c}),
            program("bios", k_bios_base, {k_bios_base + 0x08u, k_bios_base + 0x18u}),
            program("loader", k_loader_base, {k_loader_base}),
            program("overlay a", k_overlay_base, {k_overlay_base, k_overlay_base + 0x40u, k_overlay_base + 0x80u,
                                                  k_overlay_base + 0xC0u, k_overlay_base + 0x100u}),
            program("overlay b", k_overlay_base, {k_overlay_base, k_overlay_base + 0x40u, k_overlay_base + 0x80u,
                                                  k_overlay_base + 0xC0u})};
        put(programs[0], k_ram_base, k_ram);
        put(programs[0], k_ram_page_base, k_ram_page);
        put(programs[1], k_bios_base, k_bios);
        put(programs[2], k_loader_base, k_loader);
        put(programs[3], k_overlay_base, k_overlay_a);
        put(programs[4], k_overlay_base, k_overlay_b);
        const auto maps = arm_function::discover(arm_function::Arch::V5TE, programs);
        const NdsFunctionCost cost;
        for (const unsigned path : {32u, 1u}) {
            arm_function::EmitOptions options;
            options.prefix = path == 1u ? "fnt1" : "fnt32";
            options.cost = &cost;
            options.longest_path = path;
            const auto emission = arm_function::emit_functions(arm_function::Arch::V5TE, programs, maps, options);
            arm_function::write_emission(argv[1], options.prefix, arm_function::Arch::V5TE, programs, emission);
            std::printf("%s: %s,", options.prefix.c_str(), emission.bundle.c_str());
            for (const auto& s : emission.stats) std::printf(" %s %u functions", s.name.c_str(), s.functions);
            for (const auto& f : emission.files) std::printf(" %s", f.name.c_str());
            std::puts("");
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    return 0;
}
