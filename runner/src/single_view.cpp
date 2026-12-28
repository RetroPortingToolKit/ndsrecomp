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
    for (int y=0;y<rect.h/divisor;++y) {
        for (int x=0;x<rect.w/divisor;++x) {
            const auto* p=src+(rect.y+y*divisor)*stride+rect.x+x*divisor;
            if (divisor==1) {
                put(dx+x,dy+y,*p);
                continue;
            }
            // Box-filter opaque LCD artwork so one-pixel features survive.
            unsigned r=0,g=0,b=0;
            for (int j=0;j<divisor;++j) for (int i=0;i<divisor;++i) {
                const auto c=p[j*stride+i];
                r+=(c>>16)&255; g+=(c>>8)&255; b+=c&255;
            }
            const int n=divisor*divisor;
            put(dx+x,dy+y,0xff000000u|((r/n)<<16)|((g/n)<<8)|(b/n));
        }
    }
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
