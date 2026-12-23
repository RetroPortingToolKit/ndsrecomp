// Which loops count as only waiting for a status register.
#include "arm9_native_poll.h"
#include "arm_decode.h"
#include "thumb_decode.h"
#include <cstdio>
#include <vector>

namespace {
int failures = 0;
constexpr uint32_t kBase = 0x02000000;

// The read is code[read]; the answer is the length of the loop around it.
void arm(const char* name, unsigned expected, unsigned read, std::vector<uint32_t> code) {
    const unsigned got = nds_arm9_poll_loop(kBase + (read + 1) * 4, false, [&](uint32_t at) {
        const uint32_t i = (at - kBase) / 4;
        return armv4t::ArmDecoder::decode(i < code.size() ? code[i] : 0xE7FFFFFFu, at);
    });
    if (got != expected) std::printf("FAIL %s: %u, expected %u\n", name, got, expected), ++failures;
}
void thumb(const char* name, unsigned expected, unsigned read, std::vector<uint16_t> code) {
    const unsigned got = nds_arm9_poll_loop(kBase + (read + 1) * 2, true, [&](uint32_t at) {
        const uint32_t i = (at - kBase) / 2;
        return armv4t::ThumbDecoder::decode(i < code.size() ? code[i] : uint16_t(0xDE00), at);
    });
    if (got != expected) std::printf("FAIL %s: %u, expected %u\n", name, got, expected), ++failures;
}
}  // namespace

int main() {
    constexpr uint32_t ldr = 0xE5940200;    // ldr r0, [r4, #0x200]
    constexpr uint32_t ldrh = 0xE1DC00B6;   // ldrh r0, [r12, #6]
    constexpr uint32_t tst = 0xE3100302;    // tst r0, #0x08000000
    constexpr uint32_t cmp = 0xE3500000;    // cmp r0, #0
    constexpr uint32_t mov = 0xE1A01000;    // mov r1, r0
    const auto bne = [](int from, int to) { return 0x1A000000u | (uint32_t(to - from - 2) & 0xFFFFFFu); };

    arm("wait for geometry", 3, 0, {ldr, tst, bne(2, 0)});
    arm("wait for a line", 3, 0, {ldrh, cmp, bne(2, 0)});
    arm("work before the read", 4, 1, {mov, ldr, tst, bne(3, 0)});
    arm("branch to the read only", 3, 1, {mov, ldr, tst, bne(3, 1)});
    arm("a store in the loop", 0, 0, {ldr, 0xE5810000, tst, bne(3, 0)});
    arm("a store before the read", 0, 1, {0xE5810000, ldr, tst, bne(3, 0)});
    arm("a second read", 0, 0, {ldr, 0xE5912000, tst, bne(3, 0)});
    arm("a call", 0, 0, {ldr, 0xEB000010, tst, bne(3, 0)});
    arm("a coprocessor write", 0, 0, {ldr, 0xEE070F90, tst, bne(3, 0)});
    arm("a branch onward", 0, 0, {ldr, tst, bne(2, 5)});
    arm("a branch past the read", 0, 0, {ldr, mov, tst, bne(3, 1)});
    arm("a write to pc", 0, 0, {ldr, 0xE1A0F000, tst, bne(3, 0)});
    arm("not a read", 0, 0, {mov, tst, bne(2, 0)});
    arm("no branch", 0, 0, {ldr, tst});
    std::vector<uint32_t> lengthy(24, mov);
    lengthy[0] = ldr;
    lengthy[23] = bne(23, 0);
    arm("too long", 0, 0, lengthy);

    thumb("thumb wait for a line", 3, 0, {0x88C8, 0x2800, 0xD1FC});   // ldrh r0,[r1,#6]; cmp r0,#0; bne
    thumb("thumb store", 0, 0, {0x88C8, 0x6010, 0x2800, 0xD1FB});     // str r0,[r2]

    for (uint32_t a : {0x04000004u, 0x04000006u, 0x04000600u, 0x04000602u})
        if (!nds_arm9_poll_register(a)) std::printf("FAIL register %08x\n", a), ++failures;
    // Timers move on their own, and reading the others does something.
    for (uint32_t a : {0x04000100u, 0x04000130u, 0x04000180u, 0x04000184u, 0x04100000u, 0x04100010u, 0x04000604u})
        if (nds_arm9_poll_register(a)) std::printf("FAIL register %08x\n", a), ++failures;
    return failures ? 1 : 0;
}
