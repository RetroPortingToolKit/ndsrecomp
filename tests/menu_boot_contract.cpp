#include "frontend.h"
#include "runtime_arm.h"
#include "state.h"
#include <cstdio>

Cp15State g_cp15{};
extern "C" uint32_t nds_exception_base();
int main() {
    struct Row { const char* word;NdsBootMode expected; };
    const Row rows[]={{"firmware",NdsBootMode::Firmware},{"FIRMWARE",NdsBootMode::Firmware},
        {"lle",NdsBootMode::Lle},{"default",NdsBootMode::Lle},{"direct",NdsBootMode::Direct}};
    for(const auto& row:rows){NdsBootMode mode{};if(!nds_parse_boot_mode(row.word,&mode)||mode!=row.expected)return 1;}
    if(nds_parse_boot_mode("unknown",nullptr))return 2;
    for(auto cpu:{NDS_ARM9,NDS_ARM7})for(bool high:{false,true}) {
        g_nds_active=cpu;g_cp15.high_vectors=high;
        if(nds_exception_base()!=(cpu==NDS_ARM9&&high?0xffff0000u:0u))return 3;
    }
    std::puts("PASS boot_parse_table\nPASS exception_vectors");return 0;
}
