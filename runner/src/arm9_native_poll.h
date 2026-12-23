#pragma once
#include "arm_ir.h"
#include <cstdint>

// Registers that change only at events the scheduler already stops for, or by
// the CPU's own writes: DISPSTAT, VCOUNT and GXSTAT.
inline bool nds_arm9_poll_register(uint32_t address) {
    return (address&~3u)==0x04000004u||(address&~3u)==0x04000600u;
}
// Instructions in the loop around the read that ends just before pc, or 0 if
// anything in it does more than work on registers. The loop is one read, plain
// data processing and a branch back. decode(address) gives the instruction.
template<class Decode> unsigned nds_arm9_poll_loop(uint32_t pc,bool thumb,Decode decode) {
    using Op=armv4t::IrOp;
    constexpr unsigned longest=16;
    const uint32_t width=thumb?2:4,read=pc-width;
    const auto plain=[&](uint32_t at) {
        const armv4t::Instr i=decode(at);
        return !i.is_undefined&&!i.is_pc_writing&&i.op>=Op::AND&&i.op<=Op::MVN;
    };
    const armv4t::Instr load=decode(read);
    if(load.is_undefined||load.is_pc_writing||(load.op!=Op::LDR&&load.op!=Op::LDRH&&load.op!=Op::LDRB))return 0;
    uint32_t at=pc;
    while(at-pc<longest*width&&plain(at))at+=width;
    const armv4t::Instr back=decode(at);
    if(back.is_undefined||back.op!=Op::B||back.branch_target>read||at-back.branch_target>=longest*width)return 0;
    for(uint32_t before=back.branch_target;before<read;before+=width)if(!plain(before))return 0;
    return (at-back.branch_target)/width+1;
}
