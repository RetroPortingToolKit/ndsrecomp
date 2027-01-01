// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <string>
#if defined(NDS_USE_NATIVE_GL)
#include <memory>
namespace melonDS { struct GLDisplayOutput; }
// Keep the packed native and scaled surfaces alive together. Only the GL
// thread may acquire or release them, including during state export.
struct NdsRetainedDisplay {
    std::shared_ptr<const melonDS::GLDisplayOutput> owner;
    uint32_t native{},hi{};
    int width{};
    unsigned scale{};
};
NdsRetainedDisplay nds_gpu3d_retain_output();
#endif
struct SDL_Renderer;
struct SDL_Texture;
struct SDL_Window;
struct NdsGpu2dSaveState;
struct NdsComputePresentTicks;
struct NdsScreenPlacement;
namespace nds_survivors { struct Frame; }
bool nds_survivor_host_requested();
bool nds_survivor_host_start(SDL_Renderer* bottom=nullptr);
bool nds_survivor_host_enabled();
void nds_survivor_host_stop();
void nds_survivor_host_capture();
void nds_survivor_host_invalidate();
// Detach every shared target before SDL can process a pending renderer reset.
bool nds_survivor_host_reset_bottom();
// Snapshot callers first drain CPU scanline jobs. Ordinary capture never
// joins them. The host redirects GL work from the producer to its main owner.
bool nds_survivor_host_snapshot(NdsGpu2dSaveState*);
// Returned pixels belong to independent [screen][view] caches until that
// same screen/view is read again. Frame pointers require the existing CPU
// presentation ownership/join contract; read() never substitutes current().
const uint32_t* nds_survivor_host_observe(int screen,bool adaptive,uint16_t* width);
const uint32_t* nds_survivor_host_read(const nds_survivors::Frame*,int screen,bool adaptive,uint16_t* width);
std::string nds_survivor_host_json();
bool nds_survivor_host_present_top(SDL_Window*,const nds_survivors::Frame*,const uint32_t* black,const uint32_t* white,unsigned antialiasing,NdsComputePresentTicks*);
#ifdef NDS_SINGLE_SCREEN
#include <functional>
using NdsSingleOverlay=std::function<void(uint32_t*,int,int)>;
bool nds_survivor_host_present_single(SDL_Window*,const nds_survivors::Frame*,int width,unsigned aa,const NdsSingleOverlay& overlay);
#endif
bool nds_survivor_host_present_layout(SDL_Window*,const nds_survivors::Frame*,const NdsScreenPlacement&,
    const uint32_t* const black[2],const uint32_t* const white[2],unsigned antialiasing,NdsComputePresentTicks*);
SDL_Texture* nds_survivor_host_present_bottom(const nds_survivors::Frame*,int viewportWidth,int viewportHeight,const uint32_t* black,const uint32_t* white,unsigned antialiasing,NdsComputePresentTicks*);
