// Focused poisoned-code contract: the real SDK must execute changed bytes
// through every publisher, without evicting code for unrelated/same-value data.
#include "native_code_watch.h"
#include "dynarmic/interface/A32/a32.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>

static void require(bool value,const char* message) {
    if(!value){std::fprintf(stderr,"FAIL: %s\n",message);std::exit(1);}
}
struct Memory {std::array<uint8_t,4096> bytes{};uint32_t generation=0;};
struct Cpu final: Dynarmic::A32::UserCallbacks {
    Memory& memory;
    NdsNativeCodeWatch watch;
    std::unique_ptr<Dynarmic::A32::Jit> jit;
    uint64_t remaining=0,ranges=0;
    explicit Cpu(Memory& memory,Dynarmic::A32::ArchVersion architecture):memory(memory) {
        Dynarmic::A32::UserConfig config;config.callbacks=this;config.arch_version=architecture;
        jit=std::make_unique<Dynarmic::A32::Jit>(config);
    }
    uint32_t read(uint32_t a) {uint32_t word;std::memcpy(&word,memory.bytes.data()+(a&4095),4);return word;}
    std::optional<uint32_t> MemoryReadCode(uint32_t a) override {
        auto word=read(a);watch.add(&memory.generation,memory.bytes.data(),a,a&4095,word);return word;
    }
    uint8_t MemoryRead8(uint32_t a) override{return memory.bytes[a&4095];}
    uint16_t MemoryRead16(uint32_t a) override{return uint16_t(read(a));}
    uint32_t MemoryRead32(uint32_t a) override{return read(a);}
    uint64_t MemoryRead64(uint32_t a) override{return uint64_t(read(a))|uint64_t(read(a+4))<<32;}
    void invalidate(uint32_t a,size_t bytes){jit->InvalidateCacheRange(a,bytes);++ranges;}
    void store(uint32_t a,uint32_t value,unsigned bytes=4,bool own=false) {
        std::memcpy(memory.bytes.data()+(a&4095),&value,bytes);++memory.generation;
        if(own)watch.written(&memory.generation,a&4095,bytes,[&](auto a,auto n){invalidate(a,n);});
    }
    void validate(){watch.validate(&memory.generation,1,[&](auto a,auto n){invalidate(a,n);});}
    void MemoryWrite8(uint32_t a,uint8_t v) override{store(a,v,1,true);}
    void MemoryWrite16(uint32_t a,uint16_t v) override{store(a,v,2,true);}
    void MemoryWrite32(uint32_t a,uint32_t v) override{store(a,v,4,true);}
    void MemoryWrite64(uint32_t a,uint64_t v) override{MemoryWrite32(a,uint32_t(v));MemoryWrite32(a+4,uint32_t(v>>32));}
    void InterpreterFallback(uint32_t,size_t) override{require(false,"unexpected interpreter fallback");}
    void CallSVC(uint32_t) override{jit->HaltExecution();}
    void ExceptionRaised(uint32_t,Dynarmic::A32::Exception) override{require(false,"unexpected exception");}
    void AddTicks(uint64_t ticks) override{remaining=ticks<remaining?remaining-ticks:0;}
    uint64_t GetTicksRemaining() override{return remaining;}
    uint32_t run(uint32_t pc=0x100) {
        jit->ClearHalt();jit->SetCpsr(0x1f);jit->Regs()[15]=pc;remaining=8;jit->Run();return jit->Regs()[0];
    }
};
int main() {
    Memory memory;
    Cpu arm9(memory,Dynarmic::A32::ArchVersion::v5TE),arm7(memory,Dynarmic::A32::ArchVersion::v4T);
    arm9.store(0x100,0xe3a00001);arm9.store(0x104,0xef000000);
    require(arm9.run()==1&&arm7.run()==1,"both CPUs compile original bytes");
    require(arm9.run(0x2100)==1,"virtual mirror compiles original bytes");
    arm9.store(0x800,123,4,true);arm7.validate();
    arm9.store(0x100,0xe3a00001,4,true);arm7.validate();
    require(arm9.ranges==0&&arm7.ranges==0,"data-sharing page and same-value writes keep code");
    // Actual store from inside Run; SDK invalidation must defer safely.
    arm9.store(0x180,0xe5810000);arm9.store(0x184,0xef000000);
    arm9.jit->Regs()[0]=0xe3a00007;arm9.jit->Regs()[1]=0x100;arm9.run(0x180);
    arm7.validate();
    require(arm9.run()==7&&arm9.run(0x2100)==7&&arm7.run()==7,"native store invalidates both aliases and peer");
    // Page-only notifications are shared by AOT, DMA and host/mod stores.
    for(uint32_t value:{9u,11u,13u}) {
        arm9.store(0x2100,0xe3a00000|value);arm9.validate();arm7.validate();
        require(arm9.run()==value&&arm7.run()==value,"page publisher executes poisoned bytes");
    }
    arm7.store(0x100,17,1,true);arm9.validate();
    require(arm9.run()==17&&arm7.run()==17,"ARM7 byte store reaches ARM9 code");
    arm9.store(0x2100,0x0013,2,true);arm7.validate();
    require(arm9.run()==19&&arm7.run()==19,"halfword write through physical alias");
    std::array<uint8_t,8192> bytes{};std::array<uint32_t,2> generations{};
    NdsNativeCodeWatch bulk;
    bulk.add(&generations[0],bytes.data(),0x2ffc,4092,0);
    bulk.add(&generations[1],bytes.data()+4096,0x3000,0,0);
    bytes[4095]=1;bytes[4096]=2;++generations[0];++generations[1];
    std::vector<uint32_t> invalidated;
    require(bulk.validate(generations.data(),2,[&](auto address,auto){invalidated.push_back(address);})==2,
        "bulk DMA publication sees both sides of page boundary");
    require(invalidated.size()==2&&std::find(invalidated.begin(),invalidated.end(),0x2ffc)!=invalidated.end()&&
        std::find(invalidated.begin(),invalidated.end(),0x3000)!=invalidated.end(),"bulk invalidation preserves virtual ranges");
    std::puts("native code range/alias/store publication contracts passed");
}
