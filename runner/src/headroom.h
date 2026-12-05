#pragma once
#include <cstdint>
#include <string>
#include "arm9_native.h"

enum NdsHeadroomStage {NDS_HEADROOM_OTHER,NDS_HEADROOM_NEXT_EVENT,NDS_HEADROOM_ARM9,
    NDS_HEADROOM_ARM7,NDS_HEADROOM_DEVICES,NDS_HEADROOM_STAGE_COUNT};
// One simulation producer, sampled only at a joined frontend/debug boundary.
uint64_t nds_headroom_clock();
void nds_headroom_stage(NdsHeadroomStage stage);
void nds_headroom_round();
void nds_headroom_round_end();
void nds_headroom_field(uint64_t field,double wall_ms,double emu_ms,double present_ms,double work_ms);
std::string nds_headroom_json(bool records=false);
void nds_headroom_report();
bool nds_headroom_dump(const char* path);
void nds_headroom_calibrate();
void nds_headroom_native_provider(void (*provider)(NdsNativeCounters (&)[2]));
struct NdsHeadroomGpuCounters {uint64_t commands=0,swaps=0,readback_bytes=0;};
void nds_headroom_gpu_provider(void (*provider)(NdsHeadroomGpuCounters&));
enum NdsHeadroomDetail {NDS_HEADROOM_SPU,NDS_HEADROOM_3D_KICK,NDS_HEADROOM_DETAILS};
void nds_headroom_detail(NdsHeadroomDetail detail,uint64_t begin,uint64_t units=1);
void nds_headroom_switch();
struct NdsHeadroomScope {
    NdsHeadroomDetail detail;
    uint64_t begin=nds_headroom_clock(),units;
    explicit NdsHeadroomScope(NdsHeadroomDetail detail,uint64_t units=1):detail(detail),units(units){}
    ~NdsHeadroomScope(){nds_headroom_detail(detail,begin,units);}
};

struct NdsHeadroomRound {
    NdsHeadroomRound(){nds_headroom_round();nds_headroom_stage(NDS_HEADROOM_NEXT_EVENT);}
    ~NdsHeadroomRound(){nds_headroom_round_end();}
};
