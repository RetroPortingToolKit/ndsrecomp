#pragma once
#include "screen_layout.h"
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

// Hooks run on a joined frame. The title selects one accelerated display
// or supplies a world view. It never takes ownership of GPU storage.
namespace single_view {
enum class Mode { Dual, World, Top, Bottom };
inline bool requested{}, enabled{}, fit{};
inline std::atomic<Mode> mode{Mode::Dual};
struct Ram {
    const uint8_t* bytes{};
    uint32_t size{};
    bool contains(uint32_t addr,uint32_t n) const {
        return n<=size && addr-0x02000000u<=size-n;
    }
    template<class T=uint32_t> T get(uint32_t addr) const {
        T result{};
        if (contains(addr,sizeof(T))) std::memcpy(&result,bytes+(addr-0x02000000u),sizeof(T));
        return result;
    }
};
struct Surface {
    int w{},h{};
    std::vector<uint32_t> pixels;
    void reset(int width,int height) {
        w=width; h=height; pixels.assign(size_t(w)*h,0);
    }
    void put(int x,int y,uint32_t c) {
        if (unsigned(x)<unsigned(w) && unsigned(y)<unsigned(h) && c>>24)
            pixels[y*w+x]=c;
    }
    void copy(const uint32_t* src,int stride,NdsScreenRect rect,int dx,int dy,int divisor=1);
};
inline Surface restored;
inline std::atomic<unsigned> restore_serial{};
uint32_t color15(uint16_t value);
// Match each replaced OBJ piece by display, tile, shape and size.
// Different cells can share a tile base across the two displays.
struct ObjectMask {
    uint16_t shapes[2][1024]{};
    void add(int engine,unsigned tile,uint16_t a,uint16_t b) {
        if (tile<1024) shapes[engine][tile]|=1u<<((a>>14)*4+(b>>14));
    }
    bool contains(int engine,uint16_t a,uint16_t b,uint16_t c) const {
        return shapes[engine][c&1023] & (1u<<((a>>14)*4+(b>>14)));
    }
};
struct Layers {
    // OAM X in bits 0..8, Y in 16..23 and the affine flag in bit 24.
    uint32_t object_positions[2][128]{};
    uint16_t object_tiles[2][128]{};
    Surface objects[2],hud[2],geometry;
    const uint32_t* lcd[2]{};
    int visible{},width{};
};
struct Touch { int x{},y{}; bool down{}; };
struct Controls { uint16_t keys; float x,y; bool pointer; uint16_t stick; };
Ram ram();
NdsScreenPlacement layout(NdsScreenPlacement normal,int w,int h);
void read_objects(Layers&);
void sprite(Surface&,int engine,uint16_t a0,uint16_t a1,uint16_t a2);
struct Backdrop { float period; unsigned polygon; };
Backdrop backdrop();
int repeat_columns(uint32_t texture,uint32_t palette);
bool hide_object(int engine,uint16_t attr0,uint16_t attr1,uint16_t attr2);
void world_object_mask(Ram,ObjectMask&);
bool replace_object(uint16_t attr0,uint16_t attr1,uint16_t attr2);
int background_y(int engine,int bg);
void scenery(Surface&,int bg,int x,int y);
uint32_t tile8(uint16_t tile,unsigned base,int bg,int x,int y);

// Defined by the title.
bool supports(const std::string& sha);
Mode scene(Ram);
bool hud_sprite(int engine,uint16_t attr0,uint16_t attr1,uint16_t attr2);
void compose(Ram,const Layers&,Surface&);
Touch controls(Ram,Controls);
}
