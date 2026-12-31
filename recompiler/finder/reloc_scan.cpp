// reloc_scan.cpp — implementation. See reloc_scan.h for the model.

#include "reloc_scan.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdio>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include "arm_decode.h"
#include "thumb_decode.h"
#include "arm_ir.h"
#include "bus.h"
#include "cpu_state.h"
#include "interpreter.h"

namespace ndsrecomp {

namespace {

// Bytes an anchor window must span before a content match is trusted.
// 64 bytes of real code is unique in practice; anything shorter risks
// matching a coincidental byte run.
constexpr std::size_t kMinAnchor = 64;

// Instruction budget. The MPH ARM7 autoload copies ~0x28000 bytes at
// roughly six instructions per word (~250k steps); the cap is far above
// any real startup path while still bounding a tainted runaway loop.
constexpr std::size_t kMaxSteps = 4u * 1024u * 1024u;

// std::search calls allowed per region, so a pathological shadow region
// cannot turn matching into quadratic work.
constexpr int kMaxAnchorTries = 512;

// Sealed bus: reads come from the scan's own writes first, then the
// module image; everything else reads as zero (counted — a tainted value
// can only ever produce a candidate region, never an emitted copy,
// because emission requires the content match). Writes never leave the
// shadow store.
class RelocBus final : public armv4t::Bus {
public:
    RelocBus(const uint8_t* image, std::size_t size, uint32_t base)
        : image_(image), size_(size), base_(base) {}

    uint8_t read8(uint32_t addr) override { return load(addr); }
    uint16_t read16(uint32_t addr) override {
        return static_cast<uint16_t>(load(addr)) |
               (static_cast<uint16_t>(load(addr + 1)) << 8);
    }
    uint32_t read32(uint32_t addr) override {
        return  static_cast<uint32_t>(load(addr))
             | (static_cast<uint32_t>(load(addr + 1)) << 8)
             | (static_cast<uint32_t>(load(addr + 2)) << 16)
             | (static_cast<uint32_t>(load(addr + 3)) << 24);
    }

    void write8(uint32_t addr, uint8_t v) override { store(addr, v); }
    void write16(uint32_t addr, uint16_t v) override {
        store(addr, static_cast<uint8_t>(v));
        store(addr + 1, static_cast<uint8_t>(v >> 8));
    }
    void write32(uint32_t addr, uint32_t v) override {
        store(addr, static_cast<uint8_t>(v));
        store(addr + 1, static_cast<uint8_t>(v >> 8));
        store(addr + 2, static_cast<uint8_t>(v >> 16));
        store(addr + 3, static_cast<uint8_t>(v >> 24));
    }

    std::size_t shadow_bytes() const { return shadow_bytes_; }
    template<class Visitor>
    void for_each_shadow_byte(Visitor visit) const {
        std::vector<uint32_t> pages;
        pages.reserve(shadow_.size());
        for (const auto& entry : shadow_) pages.push_back(entry.first);
        std::sort(pages.begin(), pages.end());
        for (uint32_t number : pages) {
            const auto& page = shadow_.at(number);
            if (page.dense) {
                for (uint32_t i = 0; i < kPageSize; ++i)
                    if (page.dense->written[i])
                        visit((number << 12) + i, page.dense->bytes[i]);
            } else {
                for (const auto& byte : page.sparse)
                    visit((number << 12) + byte.offset, byte.value);
            }
        }
    }
    std::size_t unmapped_reads() const { return unmapped_reads_; }

private:
    uint8_t load(uint32_t addr) {
        auto it = shadow_.find(addr >> 12);
        if (it != shadow_.end()) {
            const auto& page = it->second;
            const auto offset = addr & (kPageSize - 1);
            if (page.dense) {
                if (page.dense->written[offset]) return page.dense->bytes[offset];
            } else {
                const auto byte = page.find(offset);
                if (byte != page.sparse.end() && byte->offset == offset)
                    return byte->value;
            }
        }
        if (addr >= base_ && addr - base_ < size_) return image_[addr - base_];
        ++unmapped_reads_;
        return 0;
    }

    void store(uint32_t addr, uint8_t value) {
        auto& page = shadow_[addr >> 12];
        const auto offset = addr & (kPageSize - 1);
        if (page.dense) {
            if (!page.dense->written[offset]) {
                page.dense->written.set(offset);
                ++shadow_bytes_;
            }
            page.dense->bytes[offset] = value;
            return;
        }
        auto byte = page.find(offset);
        if (byte != page.sparse.end() && byte->offset == offset) {
            byte->value = value;
        } else {
            page.sparse.insert(byte, {static_cast<uint16_t>(offset), value});
            ++shadow_bytes_;
        }
        if (page.sparse.size() == kDenseThreshold) {
            page.dense = std::make_unique<DensePage>();
            for (const auto& entry : page.sparse) {
                page.dense->bytes[entry.offset] = entry.value;
                page.dense->written.set(entry.offset);
            }
            std::vector<SparseByte>().swap(page.sparse);
        }
    }

    const uint8_t* image_;
    std::size_t size_;
    uint32_t base_;
    // Keep sparse writes proportional to their byte count. Once a page has
    // 128 distinct writes, dense storage costs at most 36 bytes per write
    // and gives startup copies/BSS clears constant-time byte lookup.
    static constexpr uint32_t kPageSize = 4096;
    static constexpr std::size_t kDenseThreshold = 128;
    struct DensePage {
        std::array<uint8_t, kPageSize> bytes{};
        std::bitset<kPageSize> written{};
    };
    struct SparseByte { uint16_t offset; uint8_t value; };
    struct ShadowPage {
        std::vector<SparseByte> sparse;
        std::unique_ptr<DensePage> dense;

        std::vector<SparseByte>::iterator find(uint32_t offset) {
            return std::lower_bound(sparse.begin(), sparse.end(), offset,
                [](const SparseByte& byte, uint32_t at) { return byte.offset < at; });
        }
        std::vector<SparseByte>::const_iterator find(uint32_t offset) const {
            return std::lower_bound(sparse.begin(), sparse.end(), offset,
                [](const SparseByte& byte, uint32_t at) { return byte.offset < at; });
        }
    };
    std::unordered_map<uint32_t, ShadowPage> shadow_;
    std::size_t shadow_bytes_ = 0;
    std::size_t unmapped_reads_ = 0;
};

// True when the window is one repeated byte — such an anchor matches a
// zero-fill or padding run anywhere and proves nothing.
bool degenerate_window(const uint8_t* p, std::size_t n) {
    for (std::size_t i = 1; i < n; ++i)
        if (p[i] != p[0]) return false;
    return true;
}

// The address of the word that says where the packed part of the module ends,
// or 0. The startup parameters are nine words, the last two a fixed mark: list
// of copies (first, end), data to copy, bss (first, end), packed end, version.
uint32_t packed_end_of_unpacked(const uint8_t* image, std::size_t size, uint32_t base) {
    const auto word = [&](std::size_t at) {
        return uint32_t(image[at]) | uint32_t(image[at + 1]) << 8 |
               uint32_t(image[at + 2]) << 16 | uint32_t(image[at + 3]) << 24;
    };
    for (std::size_t mark = 28; mark + 8 <= size; mark += 4) {
        if (word(mark) != 0xdec00621u || word(mark + 4) != 0x2106c0deu) continue;
        const uint32_t first = word(mark - 28), end = word(mark - 24);
        const bool whole = first >= base && first < end && uint64_t(end) - base <= size;
        return whole && word(mark - 8) ? base + uint32_t(mark - 8) : 0;
    }
    return 0;
}

}  // namespace

std::vector<RelocCopy> scan_relocations(const uint8_t* image,
                                        std::size_t image_size,
                                        uint32_t image_base,
                                        uint32_t entry_pc,
                                        RelocScanStats* stats_out,
                                        bool maybe_unpacked) {
    RelocScanStats stats;
    std::vector<RelocCopy> copies;

    RelocBus bus(image, image_size, image_base);
    if (maybe_unpacked)
        if (const uint32_t at = packed_end_of_unpacked(image, image_size, image_base)) bus.write32(at, 0);
    armv4t::CPUState cpu{};
    std::memset(&cpu, 0, sizeof cpu);
    cpu.cpsr.mode = static_cast<uint8_t>(armv4t::Mode::Supervisor);
    cpu.cpsr.i = true;
    cpu.cpsr.f = true;
    cpu.cpsr.t = (entry_pc & 1u) != 0;
    cpu.thumb = cpu.cpsr.t;
    cpu.R[15] = entry_pc & ~uint32_t{1};

    auto in_image = [&](uint32_t addr, uint32_t len) {
        return addr >= image_base &&
               (static_cast<uint64_t>(addr) - image_base) + len <= image_size;
    };

    // ── Execute ──────────────────────────────────────────────────────
    while (stats.steps < kMaxSteps) {
        const bool thumb = cpu.cpsr.t;
        const uint32_t pc = cpu.R[15] & (thumb ? ~uint32_t{1} : ~uint32_t{3});
        if (!in_image(pc, thumb ? 2u : 4u)) {
            // The startup path jumped into its own copy (or returned to
            // the BIOS). This is the expected, successful end of a scan.
            stats.stop_reason = "pc-left-module";
            break;
        }
        armv4t::Instr ins;
        if (thumb) {
            ins = armv4t::ThumbDecoder::decode(bus.read16(pc), pc);
        } else {
            ins = armv4t::ArmDecoder::decode(bus.read32(pc), pc);
        }
        if (ins.is_undefined) {
            stats.stop_reason = "undefined-instruction";
            break;
        }
        ++stats.steps;
        const auto r = armv4t::Interpreter::step(cpu, bus, ins, nullptr);
        if (r == armv4t::Interpreter::Result::Swi) {
            // A BIOS call from startup code: its effects are unmodeled,
            // so everything after it would be speculation.
            stats.stop_reason = "swi";
            break;
        }
        if (r == armv4t::Interpreter::Result::Undefined) {
            stats.stop_reason = "undefined-instruction";
            break;
        }
        if (r == armv4t::Interpreter::Result::NotImplemented) {
            stats.stop_reason = "unimplemented-op";
            break;
        }
    }
    if (stats.stop_reason.empty()) stats.stop_reason = "step-cap";
    stats.unmapped_reads = bus.unmapped_reads();
    stats.shadow_bytes = bus.shadow_bytes();

    // ── Coalesce shadow writes outside the module span ───────────────
    struct Region { uint32_t start; std::vector<uint8_t> bytes; };
    std::vector<Region> regions;
    bus.for_each_shadow_byte([&](uint32_t addr, uint8_t byte) {
        if (addr >= image_base && addr - image_base < image_size)
            return;  // self-modification inside the span: not an alias
        if (!regions.empty() &&
            addr == regions.back().start + regions.back().bytes.size()) {
            regions.back().bytes.push_back(byte);
        } else {
            regions.push_back(Region{addr, {byte}});
        }
    });
    stats.regions_total = regions.size();

    // ── Content-match each region against the module image ───────────
    // A copy is emitted only where the region's bytes occur at exactly
    // one image offset and stay byte-identical from there — the module's
    // own content is the proof. Anchors slide forward past unmatched
    // spans (zero-fill, stack traffic, tainted copies), so one region can
    // yield several distinct copies.
    for (const auto& region : regions) {
        const std::size_t len = region.bytes.size();
        std::size_t pos = 0;
        int tries = 0;
        bool matched_any = false;
        bool ambiguous = false;
        while (pos + kMinAnchor <= len && tries < kMaxAnchorTries) {
            const uint8_t* anchor = region.bytes.data() + pos;
            if (degenerate_window(anchor, kMinAnchor)) {
                pos += 4;
                continue;
            }
            ++tries;
            const uint8_t* first = std::search(
                image, image + image_size, anchor, anchor + kMinAnchor);
            if (first == image + image_size) {
                pos += 4;
                continue;
            }
            const uint8_t* second = std::search(
                first + 1, image + image_size, anchor, anchor + kMinAnchor);
            if (second != image + image_size) {
                // The anchor is not unique in the image; a match here
                // could bind the copy to the wrong source offset.
                ambiguous = true;
                pos += 4;
                continue;
            }
            std::size_t off = static_cast<std::size_t>(first - image);
            std::size_t n = 0;
            while (pos + n < len && off + n < image_size &&
                   region.bytes[pos + n] == image[off + n]) {
                ++n;
            }
            copies.push_back(RelocCopy{
                region.start + static_cast<uint32_t>(pos),
                image_base + static_cast<uint32_t>(off),
                static_cast<uint32_t>(n)});
            matched_any = true;
            pos += n;
        }
        if (matched_any)        ++stats.regions_matched;
        else if (ambiguous)     ++stats.regions_ambiguous;
        else                    ++stats.regions_unmatched;
    }

    if (stats_out) *stats_out = stats;
    return copies;
}

}  // namespace ndsrecomp
