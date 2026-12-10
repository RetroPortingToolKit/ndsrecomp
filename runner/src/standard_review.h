#pragma once
#if NDS_STANDARD_REVIEW
#include <recomp_diagnostics/review_server.h>
#include "savestate.h"
#include <functional>
#include <memory>
#include <string>

// Engine callbacks only; the pinned diagnostics core owns the wire protocol.
class NdsStandardReview {
    bool &paused, &running;
    NdsSavestateIdentity identity;
    std::function<void()> release_input;
    std::function<bool(const char *,const char *,char *,size_t)> capture;
    std::function<bool()> scripted;
    std::unique_ptr<RecompReviewServer,decltype(&recomp_review_destroy)> server{nullptr,recomp_review_destroy};
    std::string pending,scene="cold_start",completion="cold_start";
    bool preparing=false,ready=false;
public:
    NdsStandardReview(bool &,bool &,NdsSavestateIdentity,std::function<void()>,
        std::function<bool(const char *,const char *,char *,size_t)>,std::function<bool()>,bool separate);
    void poll();
    void presented();
};
#endif
