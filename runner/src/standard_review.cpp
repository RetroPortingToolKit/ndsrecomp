#include "standard_review.h"
#if NDS_STANDARD_REVIEW
#include "nds_build_id.h"
#include "io.h"
#include "gpu2d.h"
#include "savestate_slots.h"
#include "wifi_net.h"
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <utility>

NdsStandardReview::NdsStandardReview(bool &p,bool &r,NdsSavestateIdentity id,
    std::function<void()> release,std::function<bool(const char *,const char *,char *,size_t)> image,
    std::function<bool()> input,bool separate):paused(p),running(r),identity(std::move(id)),
    release_input(std::move(release)),capture(std::move(image)),scripted(std::move(input)) {
    RecompReviewConfig c{};c.engine="ndsrecomp";
    c.build_json="{\"purpose\":\"developer\",\"source\":\"" NDS_RUNNER_BUILD_ID "\"}";
    c.prepare="in_process";c.restart="relaunch_owner_play";c.user=this;
    c.capture_views_json=separate?"[\"presented\",\"top\",\"bottom\"]":"[\"presented\"]";
    c.status=[](void *u,RecompReviewStatus *s){
        auto &v=*static_cast<NdsStandardReview *>(u);s->paused=v.paused;s->frame=nds_event_counts().vblank9;
        s->scene=v.scene.c_str();s->scripted_input=v.scripted();
        s->phase=v.preparing?"preparing":v.paused?(v.ready?"ready":"paused"):"running";
    };
    c.prepare_case=[](void *u,const char *,const char *,const char *args,char *error,size_t size){
        auto &v=*static_cast<NdsStandardReview *>(u);char path[32768];
        int found=recomp_review_json_string(args,"state",path,sizeof path);
        if(found<0||(found&&!path[0])){std::snprintf(error,size,"Invalid state path");return false;}
        std::string why;
        if(!nds_wifi_savestate_allowed(&why)){std::snprintf(error,size,"%s",why.c_str());return false;}
        if(std::getenv("NDS_SAVESTATE_BUILD_ID")){
            std::snprintf(error,size,"Standard review requires the actual build identity");return false;
        }
        v.paused=true;v.ready=false;v.preparing=true;v.scene="pending";
        v.completion=found?"restored":"cold_start";v.pending=found?path:"";return true;
    };
    c.pause=[](void *u,char *error,size_t size){
        std::string why;if(!nds_wifi_savestate_allowed(&why)){std::snprintf(error,size,"%s",why.c_str());return false;}
        auto &v=*static_cast<NdsStandardReview *>(u);v.paused=true;v.ready=false;return true;
    };
    c.resume=[](void *u,char *error,size_t size){
        auto &v=*static_cast<NdsStandardReview *>(u);
        if(v.preparing){std::snprintf(error,size,"Scene preparation is pending");return false;}
        v.release_input();v.ready=false;v.paused=false;return true;
    };
    c.capture_png=[](void *u,const char *path,const char *view,char *error,size_t size){
        try{return static_cast<NdsStandardReview *>(u)->capture(path,view,error,size);}
        catch(const std::exception &e){std::snprintf(error,size,"%s",e.what());return false;}
    };
    c.request_quit=[](void *u){static_cast<NdsStandardReview *>(u)->running=false;};
    char error[1024];server.reset(recomp_review_create_from_env(&c,error,sizeof error));
    if(!server&&error[0])throw std::runtime_error(error);
    if(server){paused=true;preparing=true;scene="pending";}
}
void NdsStandardReview::poll(){
    if(!server)return;
    if(!pending.empty()){
        auto path=std::exchange(pending,{});std::string error;
        nds_savestate_wait_for_pending_save();
        if(nds_savestate_load_core(path,identity,&error)){
            nds_savestate_reset_host_history();nds_gpu2d_force_cpu_frames(2);
        }else{
            completion="failed";std::fprintf(stderr,"[review] state restore failed: %s\n",error.c_str());
        }
    }
    recomp_review_poll(server.get());
}
void NdsStandardReview::presented(){
    if(server&&preparing&&pending.empty()){
        preparing=false;scene=completion;ready=scene!="failed";
    }
}
#endif
