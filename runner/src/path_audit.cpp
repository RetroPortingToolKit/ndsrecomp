#include "path_audit.h"
#include "frontend.h"
#include "arm9_native.h"
#include "gpu2d.h"
#include "gpu3d.h"
#include "diagnostics.h"
#include "execution_model.h"
#include "scheduler.h"
#include "io.h"
#include "nds_build_id.h"
#include <cstdio>
#include <string>
#if defined(NDS_OFFLINE_ARM7)
#include "offline_arm7.h"
#endif
#if defined(NDS_MPH_MATH_HLE)
#include "hle_mph_math.h"
#endif
#if defined(NDS_MPH_SUBMIT_HLE)
#include "hle_mph_submit.h"
#endif
#if defined(NDS_MKDS_HLE)
#include "hle_mkds.h"
#endif
namespace {
NdsFrontendOptions options;
NdsFrontendLiveStats frontend{};
NdsGpu2dProfile two_d{};
NdsGpu3dProfile three_d{};
const char* backend="unobserved (no frontend)";
bool threaded=false,digest=false;
unsigned adaptive_workers=0;
struct Segment {
    NdsGpu2dProfile two_d{};
    NdsGpu3dProfile three_d{};
    uint64_t vblanks=0;
    std::string geometry;
};
Segment before_restore,at_frontend_close;
bool frontend_closed=false;
unsigned restores=0;
Segment segment(){
    Segment value;
    nds_gpu2d_profile(&value.two_d);nds_gpu3d_profile(&value.three_d);
    value.vblanks=nds_event_counts().vblank9;
    value.geometry=nds_gpu3d_command_batch_json();
    return value;
}
}
void nds_path_audit_configure(const NdsFrontendOptions& value){options=value;}
void nds_path_audit_before_restore(){before_restore=segment();++restores;}
void nds_path_audit_frontend_closed(const NdsFrontendLiveStats& value){
    frontend=value;nds_gpu2d_profile(&two_d);nds_gpu3d_profile(&three_d);
    at_frontend_close=segment();frontend_closed=true;
    backend=nds_gpu3d_compute_output_texture()?nds_gpu3d_compiled_accelerated_backend():"software";
    threaded=nds_gpu2d_threaded();adaptive_workers=nds_gpu2d_adaptive_workers();
    digest=nds_frontend_frame_digest_enabled();
}
void nds_path_audit_report(){
    const auto current=frontend_closed?at_frontend_close:segment();
    const bool retained=restores&&!current.vblanks;
    const auto& observed=retained?before_restore:current;
    if(retained){two_d=observed.two_d;three_d=observed.three_d;}
    std::fprintf(stderr,"[path-audit] counter_segment=%s state_load_attempts=%u; frontend/headroom totals span the session\n",retained?"before_latest_state_load":"since_latest_reset",restores);
    std::fprintf(stderr,"[path-audit] build profile=%s IPO=%s PGO=%s rings=%s; optimization/NDEBUG: build-quality line\n",
        NDS_QUALITY_PROFILE,NDS_QUALITY_IPO,NDS_QUALITY_PGO,NDS_QUALITY_RINGS);
    std::fprintf(stderr,"[path-audit] source actual=%s local_origin_main=%s declared_title_pin=%s\n",
        NDS_RUNNER_BUILD_ID,NDS_AUDIT_MAIN_SHA,NDS_AUDIT_DECLARED_PIN);
    std::fprintf(stderr,"[path-audit] guest-tiers %s; retired native/interpreter shares: instruction-share exit rows\n",nds_arm9_native_json().c_str());
    std::fprintf(stderr,"[path-audit] providers geometry=%s\n",observed.geometry.c_str());
#if defined(NDS_OFFLINE_ARM7)
    std::fprintf(stderr,"[path-audit] providers offline_arm7 selected=%d active=%d status=%s\n",nds_offline_arm7_selected(),nds_offline_arm7_active(),scheduler_offline_takeover_status());
#else
    std::fprintf(stderr,"[path-audit] providers offline_arm7=not_compiled hle_coverage_gap=%d\n",nds_performance_execution());
#endif
#if defined(NDS_MPH_MATH_HLE)
    const auto math=mph_hle::statistics();
    std::fprintf(stderr,"[path-audit] providers mph_math supported=%d calls=%llu; unsupported identity means no matching bindings\n",math.rom_supported,(unsigned long long)(math.scale_add_calls+math.cross_product_calls+math.transform_translate_calls+math.matrix_concat_calls));
#endif
#if defined(NDS_MPH_SUBMIT_HLE)
    const auto submit=mph_submit::statistics();
    std::fprintf(stderr,"[path-audit] providers mph_submit supported=%d calls=%llu\n",submit.rom_supported,(unsigned long long)submit.submit_calls);
#endif
#if defined(NDS_MKDS_HLE)
    const auto mkds=mkds_hle::statistics();
    std::fprintf(stderr,"[path-audit] providers mkds supported=%d groups=%u math_calls=%llu; stream/card/model profiles: execution identity\n",mkds.rom_supported,mkds.group_mask,(unsigned long long)(mkds.scale_add+mkds.cross_product+mkds.transform_translate+mkds.matrix_concat));
#endif
    std::fprintf(stderr,"[path-audit] renderers actual3D=%s native_geometry=%d software2D_threaded_lines=%llu inline_lines=%llu; software work in HLE is a coverage gap\n",backend,nds_gpu3d_has_native_geometry(),(unsigned long long)two_d.threaded_lines,(unsigned long long)two_d.inline_lines);
    const double ms=frontend.freq?1000.0/frontend.freq:0;
    std::fprintf(stderr,"[path-audit] present host_frames=%llu guest_vblank9=%llu direct2D_frames=%llu upload_ms=%.3f draw_ms=%.3f swap_ms=%.3f readback_calls=%llu readback_ms=%.3f\n",(unsigned long long)frontend.frames,(unsigned long long)observed.vblanks,(unsigned long long)two_d.direct_frames,frontend.upload_ticks*ms,frontend.draw_ticks*ms,frontend.swap_ticks*ms,(unsigned long long)three_d.compute_readback_calls,three_d.compute_readback_ns/1e6);
    std::fprintf(stderr,"[path-audit] threads cpu_present_handoff=%d threaded2D=%d adaptive_helpers=%u; handoff=0 keeps simulation and 3D/present on the frontend thread\n",frontend.cpu_render_handoff,threaded,adaptive_workers);
    std::fprintf(stderr,"[path-audit] initial_mode network=%d local_wireless=%d adaptive=%u scale=%u interpolation=%s turbo=%d\n",options.network.enabled,options.local_wireless.enabled,unsigned(options.adaptive_screens&options.adaptive_supported),unsigned(options.internal_resolution),nds_frame_interpolation_name(options.frame_interpolation),options.tab_turbo);
    std::fprintf(stderr,"[path-audit] side_services diagnostics=%d frame_digest=%d network_capture=%d; recording choices remain in Mods\n",nds_diagnostics_enabled(),digest,!options.network.capture_out.empty());
    std::fprintf(stderr,"[path-audit] title expected_rom=%s compiled_manifest=%s execution=%s\n",options.expected_rom_sha1.c_str(),NDS_AUDIT_MANIFEST_SHA256,nds_execution_model_identity());
}
