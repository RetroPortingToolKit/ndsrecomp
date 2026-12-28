#include "single_view.h"
#include "state.h"

namespace single_view {
Ram ram() {
    BusRegion mem{};
    if (!enabled || !bus_get_region("mainram",&mem)) return {};
    return {mem.ptr,mem.len};
}

void Surface::copy(const uint32_t* src,int stride,NdsScreenRect rect,int dx,int dy,int divisor) {
    if (!src || divisor<1 || rect.x<0 || rect.y<0 || rect.x+rect.w>stride || rect.y+rect.h>192) return;
    for (int y=0;y<rect.h/divisor;++y)
        for (int x=0;x<rect.w/divisor;++x)
            put(dx+x,dy+y,src[(rect.y+y*divisor)*stride+rect.x+x*divisor]);
}

NdsScreenPlacement layout(NdsScreenPlacement normal,int w,int h) {
    if (mode==Mode::Dual) return normal;
    const int width=normal.width;
    NdsScreenPlacement p{};
    p.main_screen=mode==Mode::Bottom;
    p.width=fit && h>0 ? std::clamp(int(std::lround(96.0*w/h))*2,256,width) : width;
    p.height=192;
    p.screens[p.main_screen]={(p.width-width)/2,0,width,192};
    return p;
}
}
