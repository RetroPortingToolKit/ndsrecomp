#include "headroom.h"
#include "arm9_native.h"
#include <array>
#include <chrono>
#include <cstdio>
#include <algorithm>
#include <fstream>
#if defined(_MSC_VER) && (defined(_M_X64)||defined(_M_IX86))
#include <intrin.h>
#elif defined(__i386__)||defined(__x86_64__)
#include <cpuid.h>
#include <x86intrin.h>
#endif

namespace {
using Clock=std::chrono::steady_clock;
bool invariant_tsc() {
#if defined(_MSC_VER) && (defined(_M_X64)||defined(_M_IX86))
    int regs[4];__cpuid(regs,0x80000000);
    if(uint32_t(regs[0])<0x80000007u)return false;
    __cpuid(regs,0x80000007);return (regs[3]&(1<<8))!=0;
#elif defined(__i386__)||defined(__x86_64__)
    unsigned a,b,c,d;
    return __get_cpuid(0x80000007u,&a,&b,&c,&d)&&(d&(1u<<8));
#else
    return false;
#endif
}
const bool use_tsc=invariant_tsc();
struct Record {
    uint64_t field=0,rounds=0;
    std::array<double,NDS_HEADROOM_STAGE_COUNT> stages{};
    std::array<double,NDS_HEADROOM_DETAILS> details{};
    std::array<uint64_t,NDS_HEADROOM_DETAILS> units{};
    uint64_t switches=0;
    double wall=0,emu=0,present=0,work=0;
    NdsNativeCounters native[2]{};
    NdsHeadroomGpuCounters gpu{};
};
constexpr size_t capacity=16384;
std::array<Record,capacity> ring{};
std::array<Record,capacity> stalls{};
uint64_t fields=0,stall_count=0,stall_dropped=0,rounds=0,last_rounds=0;
std::array<uint64_t,NDS_HEADROOM_STAGE_COUNT> totals{},previous{};
uint64_t phase_start=0;
constexpr unsigned stage_sample_period=31;
bool sample_phase=false;
uint64_t field_record_ticks=0,detail_calls=0;
NdsHeadroomStage phase=NDS_HEADROOM_OTHER;
NdsNativeCounters last_native[2]{};
Clock::time_point calibration_wall=Clock::now();
uint64_t calibration_ticks=0;
double ticks_per_ms=use_tsc?0:1e6;
double boundary_cost_ns=0;
Record sums{};
void (*native_provider)(NdsNativeCounters (&)[2])=nullptr;
void (*gpu_provider)(NdsHeadroomGpuCounters&)=nullptr;
NdsHeadroomGpuCounters last_gpu{};
std::array<uint64_t,NDS_HEADROOM_DETAILS> detail_ticks{},detail_previous{},detail_units{},units_previous{};
uint64_t switches=0,last_switches=0;
bool keep_next=false;
const char* names[]={"outside_rounds","next_event","arm9","arm7","devices"};
std::string record_json(const Record& r) {
    std::string out="{\"field\":"+std::to_string(r.field)+",\"wall_ms\":"+std::to_string(r.wall)+
        ",\"emu_ms\":"+std::to_string(r.emu)+",\"present_ms\":"+std::to_string(r.present)+
        ",\"work_ms\":"+std::to_string(r.work)+",\"pacer_and_frontend_ms\":"+std::to_string(std::max(0.0,r.wall-r.emu-r.present))+
        ",\"rounds\":"+std::to_string(r.rounds);
    for(unsigned i=0;i<NDS_HEADROOM_STAGE_COUNT;++i)out+=",\""+std::string(names[i])+"_ms\":"+std::to_string(r.stages[i]);
    out+=",\"switches\":"+std::to_string(r.switches)+",\"spu_ms\":"+std::to_string(r.details[NDS_HEADROOM_SPU])+
        ",\"spu_samples\":"+std::to_string(r.units[NDS_HEADROOM_SPU])+
        ",\"frame_3d_kick_ms\":"+std::to_string(r.details[NDS_HEADROOM_3D_KICK])+
        ",\"new_3d_pictures\":"+std::to_string(r.units[NDS_HEADROOM_3D_KICK]);
    out+=",\"gx_commands\":"+std::to_string(r.gpu.commands)+",\"gx_swaps\":"+std::to_string(r.gpu.swaps)+
        ",\"readback_bytes\":"+std::to_string(r.gpu.readback_bytes)+",\"native\":[";
    for(unsigned i=0;i<2;++i) {
        const auto& n=r.native[i];if(i)out+=",";
        out+="{\"compiled_blocks\":"+std::to_string(n.compiled)+",\"full_clears\":"+std::to_string(n.clears)+
            ",\"range_invalidations\":"+std::to_string(n.ranges)+",\"entries\":"+std::to_string(n.entries)+
            ",\"reference_stops\":"+std::to_string(n.floors)+",\"compile_bearing_run_ms\":"+std::to_string(n.compile_ns/1e6)+
            ",\"sampled_executor_ns\":"+std::to_string(n.sampled_run_ns)+",\"executor_samples\":"+std::to_string(n.run_samples)+"}";
    }
    return out+"]}";
}
}
uint64_t nds_headroom_clock() {
#if defined(_M_X64)||defined(_M_IX86)||defined(__i386__)||defined(__x86_64__)
    if(use_tsc)return __rdtsc();
#endif
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}
void nds_headroom_stage(NdsHeadroomStage next) {
    if(!sample_phase)return;
    const uint64_t now=nds_headroom_clock();
    if(phase_start)totals[phase]+=(now-phase_start)*stage_sample_period;
    phase_start=now;phase=next;
}
void nds_headroom_round(){sample_phase=(++rounds%stage_sample_period)==1;}
void nds_headroom_round_end(){
    if(sample_phase)nds_headroom_stage(NDS_HEADROOM_OTHER);
    phase_start=0;sample_phase=false;
}
void nds_headroom_calibrate() {
    // Bounded startup measurement of the actual timestamp/accounting calls.
    // No game timing leg, worker, sleep or external sampler is needed.
    constexpr unsigned iterations=8192;
    const auto start=Clock::now();const auto ticks=nds_headroom_clock();
    for(unsigned i=0;i<iterations;++i) {
        nds_headroom_round();
        nds_headroom_stage(NDS_HEADROOM_NEXT_EVENT);nds_headroom_stage(NDS_HEADROOM_ARM9);
        nds_headroom_stage(NDS_HEADROOM_ARM7);nds_headroom_stage(NDS_HEADROOM_DEVICES);
        nds_headroom_round_end();
    }
    const auto end_ticks=nds_headroom_clock();const auto end=Clock::now();
    const double ns=std::chrono::duration<double,std::nano>(end-start).count();
    boundary_cost_ns=ns/iterations;
    if(use_tsc&&ns>0)ticks_per_ms=double(end_ticks-ticks)*1e6/ns;
    totals.fill(0);previous.fill(0);phase_start=0;phase=NDS_HEADROOM_OTHER;
    rounds=last_rounds=0;sample_phase=false;
    calibration_wall=end;calibration_ticks=end_ticks;
}
void nds_headroom_switch(){++switches;}
void nds_headroom_native_provider(void (*provider)(NdsNativeCounters (&)[2])){native_provider=provider;}
void nds_headroom_gpu_provider(void (*provider)(NdsHeadroomGpuCounters&)){gpu_provider=provider;}
void nds_headroom_detail(NdsHeadroomDetail detail,uint64_t begin,uint64_t units) {
    ++detail_calls;
    detail_ticks[detail]+=nds_headroom_clock()-begin;detail_units[detail]+=units;
}
void nds_headroom_field(uint64_t field,double wall,double emu,double present,double work) {
    const uint64_t record_start=nds_headroom_clock();
    nds_headroom_stage(NDS_HEADROOM_OTHER);
    const auto now=Clock::now();const uint64_t ticks=nds_headroom_clock();
    if(!calibration_ticks){calibration_ticks=ticks;calibration_wall=now;}
    if(use_tsc) {
        const double ms=std::chrono::duration<double,std::milli>(now-calibration_wall).count();
        if(ms>=100)ticks_per_ms=double(ticks-calibration_ticks)/ms;
    }
    Record r;r.field=field;r.wall=wall;r.emu=emu;r.present=present;r.work=work;
    r.rounds=rounds-last_rounds;last_rounds=rounds;
    r.switches=switches-last_switches;last_switches=switches;sums.switches+=r.switches;
    for(unsigned i=0;i<NDS_HEADROOM_DETAILS;++i) {
        r.details[i]=ticks_per_ms?double(detail_ticks[i]-detail_previous[i])/ticks_per_ms:0;
        r.units[i]=detail_units[i]-units_previous[i];
        detail_previous[i]=detail_ticks[i];units_previous[i]=detail_units[i];
        sums.details[i]+=r.details[i];sums.units[i]+=r.units[i];
    }
    for(unsigned i=0;i<NDS_HEADROOM_STAGE_COUNT;++i) {
        r.stages[i]=ticks_per_ms?double(totals[i]-previous[i])/ticks_per_ms:0;
        previous[i]=totals[i];
    }
    r.stages[NDS_HEADROOM_OTHER]=std::max(0.0,emu-r.stages[NDS_HEADROOM_NEXT_EVENT]-r.stages[NDS_HEADROOM_ARM9]-r.stages[NDS_HEADROOM_ARM7]-r.stages[NDS_HEADROOM_DEVICES]);
    for(unsigned i=0;i<NDS_HEADROOM_STAGE_COUNT;++i)sums.stages[i]+=r.stages[i];
    NdsNativeCounters counters[2];if(native_provider)native_provider(counters);
    for(unsigned i=0;i<2;++i) {
        r.native[i]=counters[i]-last_native[i];last_native[i]=counters[i];sums.native[i]+=r.native[i];
    }
    NdsHeadroomGpuCounters gpu;if(gpu_provider)gpu_provider(gpu);
    const auto delta=[](uint64_t now,uint64_t old){return now>=old?now-old:now;};
    r.gpu={delta(gpu.commands,last_gpu.commands),delta(gpu.swaps,last_gpu.swaps),delta(gpu.readback_bytes,last_gpu.readback_bytes)};
    last_gpu=gpu;sums.gpu.commands+=r.gpu.commands;sums.gpu.swaps+=r.gpu.swaps;sums.gpu.readback_bytes+=r.gpu.readback_bytes;
    const bool stalled=work>1000.0/59.8261*1.5;
    auto retain=[&](const Record& v){if(stall_count<capacity)stalls[stall_count++]=v;else ++stall_dropped;};
    if(stalled&&fields&&!keep_next)retain(ring[(fields-1)%capacity]);
    if(stalled||keep_next)retain(r);
    keep_next=stalled;
    ring[fields++%capacity]=r;
    sums.wall+=wall;sums.emu+=emu;sums.present+=present;sums.work+=work;sums.rounds+=r.rounds;
    field_record_ticks+=nds_headroom_clock()-record_start;
}
std::string nds_headroom_json(bool records) {
    std::string out="{\"clock\":\""+std::string(use_tsc?"invariant-tsc":"steady-clock")+"\",\"cpu_order\":[\"arm9\",\"arm7\"],\"fields\":"+std::to_string(fields)+
        ",\"ticks_per_ms\":"+std::to_string(ticks_per_ms)+",\"totals\":"+record_json(sums)+
        ",\"stage_sample_period\":"+std::to_string(stage_sample_period)+
        ",\"measured_round_recorder_cost_ns\":"+std::to_string(boundary_cost_ns)+
        ",\"measured_field_record_ms\":"+std::to_string(ticks_per_ms?field_record_ticks/ticks_per_ms:0)+
        ",\"estimated_phase_timing_cost_ms\":"+std::to_string(boundary_cost_ns*rounds/1e6)+
        ",\"detail_clock_pairs\":"+std::to_string(detail_calls)+
        ",\"stall_records\":"+std::to_string(stall_count)+",\"stall_records_dropped\":"+std::to_string(stall_dropped);
    if(records) {
        out+=",\"records\":[";
        const uint64_t first=fields>capacity?fields-capacity:0;
        for(uint64_t i=first;i<fields;++i){if(i!=first)out+=",";out+=record_json(ring[i%capacity]);}
        out+="],\"stalls\":[";
        for(uint64_t i=0;i<stall_count;++i){if(i)out+=",";out+=record_json(stalls[i]);}out+="]";
    }
    return out+"}";
}
void nds_headroom_report(){std::fprintf(stderr,"[headroom] %s\n",nds_headroom_json().c_str());}
bool nds_headroom_dump(const char* path) {
    std::ofstream output(path,std::ios::binary);output<<nds_headroom_json(true)<<'\n';return bool(output);
}
