#pragma once
#include "single_view.h"
#include "streaming_lz.h"
#include <array>

// Read 4bpp BAC cells directly from a resident Nitro archive. No task
// allocation, VRAM uploads or writes to the game's event lists.
namespace single_view {
class BacBank {
    Ram m;
    unsigned tileUnit;
    uint32_t table{},base{},size{},count{};
    struct Tiles {
        Ram m;
        std::array<uint8_t,2048> data;
        bool valid=true;
        uint8_t input(uint32_t i) { return m.get<uint8_t>(i); }
        uint8_t output(uint32_t i) {
            if (i<data.size()) return data[i];
            valid=false;
            return 0;
        }
        void write(uint32_t i,uint8_t v) {
            if (i<data.size()) data[i]=v;
            else valid=false;
        }
        bool load(uint32_t p,uint32_t end,unsigned bytes,unsigned offset) {
            if (p>end || end-p<4 || bytes>data.size()) return false;
            const auto h=m.get(p);
            const auto length=h>>8;
            if (!(h&255)) {
                if (length>end-p-4 || offset>length || bytes>length-offset) return false;
                std::memcpy(data.data(),m.bytes+(p-0x02000000u+4+offset),bytes);
                return true;
            }
            if ((h&255)!=0x10 || offset || length!=bytes) return false;
            nds_lz::State state{};
            state.input=p+4;
            state.available=end-state.input;
            state.remaining=bytes;
            state.phase=nds_lz::Phase::Output;
            nds_lz::run(state,*this,bytes*128);
            return valid && state.output==bytes && state.remaining==0;
        }
    };
public:
    BacBank(Ram mem,uint32_t archive,unsigned objUnit):m(mem),tileUnit(objUnit) {
        if (m.get(archive)!=0x4352414e || m.get(archive+16)!=0x46415442) return;
        const auto total=m.get(archive+8);
        if (!m.contains(archive,total) || total<32) return;
        const auto names=archive+16+m.get(archive+20);
        if (names<archive+28 || names>archive+total-8 || m.get(names)!=0x464e5442) return;
        const auto data=names+m.get(names+4);
        if (data<names+8 || data>archive+total-8 || m.get(data)!=0x46494d47) return;
        base=data+8;
        size=archive+total-base;
        table=archive+28;
        count=std::min<unsigned>((names-table)/8,m.get<uint16_t>(archive+24));
    }
    uint32_t file(unsigned id) const {
        if (id>=count) return 0;
        const auto start=m.get(table+8*id),end=m.get(table+8*id+4);
        return end<=size && start<end && m.get(base+start)==0x0a434142 ? base+start : 0;
    }
    static bool partSize(unsigned a,unsigned b,int& w,int& h) {
        if ((a>>14)==3 || (a&0x2000)) return false;
        constexpr int widths[]={8,16,8,16,32,8,32,32,16,64,64,32};
        constexpr int heights[]={8,8,16,16,8,32,32,16,32,64,32,64};
        const int shape=(b>>14)*3+(a>>14);
        w=widths[shape];
        h=heights[shape];
        return true;
    }
    // Mark all the hardware pieces of a resident 4bpp cell. A partly
    // culled cell need not have its first piece present in OAM.
    void maskCell(ObjectMask& mask,int engine,unsigned tile,unsigned id,uint32_t current) const {
        const auto bac=file(id);
        if (!bac || !current || tile>=1024 || !tileUnit) return;
        const auto end=base+m.get(table+8*id+4);
        const auto cell=bac+m.get(bac+12)+current;
        if (cell<bac || cell>end || end-cell<16) return;
        const auto count=m.get<uint16_t>(cell);
        if (count>128 || count>(end-cell-16)/8) return;
        const bool indexed=m.get<uint16_t>(cell+2)&1;
        for (int i=0;i<count;++i) {
            const auto part=cell+16+i*8;
            const auto a=m.get<uint16_t>(part),b=m.get<uint16_t>(part+2);
            int w,h;
            if (!partSize(a,b,w,h)) return;
            const unsigned offset=indexed ? m.get<uint16_t>(part+4)&1023 : 0;
            mask.add(engine,tile+offset,a,b);
            if (!indexed) tile+=(w*h/2+tileUnit-1)/tileUnit;
        }
    }
    void draw(Surface& dst,int x,int y,unsigned id,unsigned anim,unsigned flip,
              uint32_t current=0) const {
        const auto bac=file(id);
        if (!bac || anim>=m.get<uint16_t>(bac+32)) return;
        const auto end=base+m.get(table+8*id+4);
        auto inside=[&](uint32_t p,uint32_t n) { return p>=bac && p<=end && n<=end-p; };
        const auto animations=bac+m.get(bac+4),scripts=bac+m.get(bac+8);
        const auto frames=bac+m.get(bac+12),colors=bac+m.get(bac+16),images=bac+m.get(bac+20);
        if (!inside(animations,12+anim*8) || !inside(scripts,8) || !inside(frames,4) ||
            !inside(colors,4) || !inside(images,4)) return;
        auto cmd=scripts+m.get(animations+4+anim*8);
        // An animator can point to the loop instruction after its last
        // display command. Retain its displayed cell across that boundary.
        if (current) {
            auto p=cmd;
            for (int i=0;i<256 && inside(p,8) && p<frames;++i) {
                const auto op=m.get<uint16_t>(p),len=m.get<uint16_t>(p+2);
                if (op==1 && m.get(p+4)==current) { cmd=p; break; }
                if (len<4 || op==4 || op==5) break;
                p+=len;
            }
        }
        if (!inside(cmd,12) || m.get(cmd)!=0x00080001 || m.get<uint16_t>(cmd+8)!=2) return;
        const auto cell=frames+m.get(cmd+4);
        const auto len=m.get<uint16_t>(cmd+10);
        if (!inside(cell,16) || len<12 || !inside(cmd+8,len+12)) return;
        const int pieces=m.get<uint16_t>(cell);
        if (pieces>128 || !inside(cell+16,pieces*8)) return;
        const auto paletteCmd=cmd+8+len;
        if (m.get<uint16_t>(paletteCmd)!=3) return;
        const auto palette=colors+m.get(paletteCmd+4)+4;
        if (!inside(palette,32)) return;
        const int px=m.get<int16_t>(cell+12),py=m.get<int16_t>(cell+14);
        Tiles tiles{m,{}};
        for (int i=pieces-1;i>=0;--i) {
            const auto part=cell+16+i*8;
            const auto a=m.get<uint16_t>(part),b=m.get<uint16_t>(part+2);
            int w,h;
            if (!partSize(a,b,w,h)) continue;
            int ox=(b&511)-px,oy=(a&255)-py;
            if (flip&1) ox=-ox-w;
            if (flip&2) oy=-oy-h;
            ox+=x; oy+=y;
            if (ox>=dst.w || oy>=dst.h || ox<=-w || oy<=-h) continue;
            const int block=std::min(i,(len-4)/8-1);
            const auto offset=m.get(cmd+12+block*8);
            // Indexed cells share one sheet. The tile number uses the engine's OBJ stride.
            const unsigned tile=m.get<uint16_t>(cell+2)&1 ? m.get<uint16_t>(part+4)&1023 : 0;
            if (offset>=end-images || !tiles.load(images+offset,end,w*h/2,tile*tileUnit)) continue;
            const auto flips=flip^(b>>12);
            for (int v=0;v<h;++v) for (int u=0;u<w;++u) {
                const int off=((v/8)*(w/8)+u/8)*32+(v%8)*4+(u%8)/2;
                const int idx=(tiles.data[off]>>(4*(u&1)))&15;
                if (idx) dst.put(ox+((flips&1)?w-1-u:u),oy+((flips&2)?h-1-v:v),
                                 color15(m.get<uint16_t>(palette+idx*2)));
            }
        }
    }
};
}
