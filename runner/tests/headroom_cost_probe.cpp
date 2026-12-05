#include "headroom.h"
#include "native_write_census.h"
#include <chrono>
#include <cstdio>

namespace {
NdsNativeWriteCensus census;
NdsNativeCounters counters[2]{};
// The no-inline call conservatively includes call overhead and prevents the
// optimizer collapsing a replay into its final ring/counter values.
#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
void record_write(unsigned i) {census.record(i&1,i&1,0x02000000u+i,0x02300000u);}
void native_counts(NdsNativeCounters (&out)[2]) {out[0]=counters[0];out[1]=counters[1];}
void gpu_counts(NdsHeadroomGpuCounters& out) {out={counters[0].entries,counters[1].entries,0};}
}
int main() {
    // One finite replay of the observed SM64 diagnostic call schedule. The
    // census count is an upper bound: all startup+route events / route fields.
    // No game, graphics, timing comparison or acceptance result is simulated.
    constexpr unsigned fields=1024,rounds=3990,entries=5014,spu=548,writes=224;
    nds_headroom_native_provider(native_counts);nds_headroom_gpu_provider(gpu_counts);nds_headroom_calibrate();
    const auto start=std::chrono::steady_clock::now();
    for(unsigned f=0;f<fields;++f) {
        for(unsigned r=0;r<rounds;++r) {
            NdsHeadroomRound round;
            nds_headroom_stage(NDS_HEADROOM_ARM9);
            nds_headroom_stage(NDS_HEADROOM_ARM7);
            nds_headroom_stage(NDS_HEADROOM_DEVICES);
        }
        for(unsigned i=0;i<580;++i)nds_headroom_switch();
        for(unsigned i=0;i<spu;++i){NdsHeadroomScope scope(NDS_HEADROOM_SPU);}
        {NdsHeadroomScope scope(NDS_HEADROOM_3D_KICK);scope.units=f&1;}
        // Entry/floor counters predate this recorder; supply their values
        // without charging their existing per-entry increments a second time.
        counters[0].entries+=2609;counters[1].entries+=2405;
        counters[0].floors+=35;counters[1].floors+=423;
        for(unsigned i=0;i<entries;++i) {
            auto& c=counters[i&1];
            if(i%61==0) {
                const auto begin=std::chrono::steady_clock::now();
                c.sampled_run_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now()-begin).count();++c.run_samples;
            }
        }
        for(unsigned i=0;i<writes;++i)record_write(i);
        nds_headroom_field(f,0,0,0,26.0); // Also exercise retained stalls/neighbours.
    }
    const double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
    std::printf("{\"kind\":\"diagnostic-call-cost-only\",\"synthetic\":true,\"fields\":%u,"
        "\"rounds_per_field\":%u,\"native_entries_per_field\":%u,\"spu_calls_upper_bound\":%u,"
        "\"write_census_calls_upper_bound\":%u,\"stall_retention\":\"every_field\",\"ms_per_field\":%.9f,\"census_events\":%llu}\n",
        fields,rounds,entries,spu,writes,ms/fields,(unsigned long long)census.write_cause_count);
    return census.write_cause_count==uint64_t(fields)*writes?0:1;
}
