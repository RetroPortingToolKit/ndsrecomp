#include "arm9_native.h"

#if !defined(NDS_ARM9_DYNARMIC)
bool nds_arm9_native_run() { return false; }
void nds_arm9_native_counters(NdsNativeCounters (&out)[2]) {out[0]={};out[1]={};}
bool nds_arm9_native_supported() { return false; }
bool nds_arm9_observation_service() { return false; }
void nds_arm9_native_note_write() {}
void nds_arm9_native_note_write_pages(const uint32_t*, uint32_t) {}
void nds_arm9_native_flush_writes() {}
void nds_arm9_native_clear() {}
void nds_arm7_native_release() {}
void nds_arm9_native_census(bool, bool) {}
std::string nds_arm9_native_json() { return "{\"available\":false}"; }
std::string nds_arm9_native_invalidations_json() {return "{\"available\":false}";}
std::string nds_arm9_native_compilation_json(bool) { return "{\"available\":false}"; }
void nds_arm9_native_prepare_initialize(const std::string&) {}
bool nds_arm9_native_prepare_idle(uint32_t) { return false; }
std::string nds_arm9_native_preparation_json() { return "{\"available\":false}"; }
#else
#include "state.h"
#include "tier3.h"
#include "execution_model.h"
#include "arm_decode.h"
#include "thumb_decode.h"
#include "native_service_entries.h"
#include "native_ram.h"
#if defined(NDS_NATIVE_PUBLISHED_STORES)
#include "native_store_pages.h"
#endif
#include "arm9_native_ir.h"
#include "arm9_native_watch.h"
#include "native_code_watch.h"
#include "native_write_census.h"
#include "arm9_native_options.h"
#if defined(NDS_NATIVE_CONTROL) || defined(NDS_ARM9_OBSERVATION_SERVICE)
#include "native_control.h"
#endif
#include "io.h"
#include "scheduler.h"
#include "profile_report.h"
#include "sha1.h"
#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/frontend/A32/a32_ir_emitter.h"
#include "dynarmic/frontend/A32/a32_types.h"
#include "dynarmic/ir/terminal.h"
#include <algorithm>
#include <chrono>
#include <bit>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(NDS_OFFLINE_ARM7)
#include "offline_arm7.h"
#endif
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif

bool nds_arm9_observation_service() {
#if defined(NDS_ARM9_OBSERVATION_SERVICE)
    static const bool enabled=[] {
        const char* value=std::getenv("NDS_ARM9_OBSERVATION_SERVICE");
        return !value||std::strcmp(value,"0")!=0;
    }();
    return enabled&&nds_performance_execution();
#else
    return false;
#endif
}

namespace {
// Explicit simulated-timing profiles: two cycles of the executing CPU per
// translated instruction. ARM7 has its own identified optional profile.
// Guest time remains independent of host elapsed time. Device accesses complete
// through the existing bus, then leave JIT execution at the instruction boundary.
constexpr uint64_t cycles_per_instruction=2;
bool diagnostic() {static const bool on=std::getenv("NDS_ARM9_NATIVE_DIAGNOSTIC")!=nullptr;return on;}
bool batched_writes() {
    return true;
}
bool ram_transactions() {
    static const bool enabled=[] {
        const char* value=std::getenv("NDS_NATIVE_RAM_TRANSACTIONS");
        return !value||std::strcmp(value,"0")!=0;
    }();
    return enabled;
}
bool published_stores() {
#if defined(NDS_NATIVE_PUBLISHED_STORES)
    static const bool enabled=[] {
        const char* value=std::getenv("NDS_NATIVE_PUBLISHED_STORES");
        return ram_transactions()&&(!value||std::strcmp(value,"0")!=0);
    }();
    return enabled;
#else
    return false;
#endif
}
#if defined(NDS_NATIVE_PUBLISHED_STORES)
std::unordered_set<const uint32_t*> store_protected_pages;
void protect_store_page(const uint32_t* generation);
#endif
bool census_enabled=false;
bool compilation_census() {
    static const bool on=[] {const char* v=std::getenv("NDS_NATIVE_COMPILE_CENSUS");return v&&std::strcmp(v,"1")==0;}();
    return on;
}
bool preparation_selected=false;
bool preparation_enabled() {
    static const bool enabled=[] {const char* v=std::getenv("NDS_NATIVE_PREPARE");return !v||std::strcmp(v,"0")!=0;}();
    return preparation_selected&&enabled;
}
#if defined(NDS_MKDS_PERFORMANCE)
struct PreparationPage {uint32_t address,first,end;const char* sha1;};
#include "mkds_native_preparation.inc"
struct PreparationProgress {
    const uint32_t* generation=nullptr;
    uint32_t value=0,next=0;
    bool checked=false,matched=false;
};
#endif
class Native final : public Dynarmic::A32::UserCallbacks,public NdsNativeWriteCensus {
public:
    const NdsCpu cpu;
    std::unique_ptr<Dynarmic::A32::Jit> jit;
    std::array<uint32_t,16>* registers=nullptr;
    std::array<uint32_t,64>* extensions=nullptr;
    NdsNativeCodeWatch watches;
    std::unordered_map<uint64_t,uint64_t> floor_census;
    std::unordered_map<uint64_t,uint64_t> entry_census,read_census,write_census;
    uint64_t census_dropped=0;
    std::unordered_set<uint64_t> compiled_locations;
    uint64_t compiled_blocks=0,recompiled_blocks=0,compile_census_dropped=0;
#if defined(NDS_MKDS_PERFORMANCE)
    std::array<PreparationProgress,std::size(preparation_pages)> preparation_progress{};
    size_t preparation_cursor=0;
    bool preparation_full=false,preparation_done=false;
    uint64_t preparation_epoch=~uint64_t(0);
    uint64_t preparation_requests=0,preparation_mismatches=0,preparation_ns=0,preparation_max_ns=0;
#endif
    void census(std::unordered_map<uint64_t,uint64_t>& counts,uint64_t key) {
        if(!census_enabled)return;
        auto at=counts.find(key);
        if(at!=counts.end())++at->second;
        else if(counts.size()<16384)counts.emplace(key,1);
        else ++census_dropped;
    }
    uint64_t access_key(uint32_t address) const {
        return uint64_t((*registers)[15]|((jit->Cpsr()&CPSR_T_BIT)?1u:0u))<<32|address;
    }
    uint64_t checks_by_cpu[2]={};
    uint64_t remaining=0,entries=0,instructions=0,floors=0,devices=0,invalidations=0;
    uint64_t write_notifications=0,deferred_notifications=0,write_batches=0;
    uint64_t precise_notifications=0,precise_code_hits=0;
    uint64_t range_invalidations=0;
    uint64_t mapping_clears=0,cp15_clears=0,restore_clears=0;
    uint64_t capacity_clears=0;
    bool requested_cache_invalidation=false;
    uint64_t compile_bearing_run_ns=0;
    uint64_t sampled_run_ns=0,run_samples=0;
    std::chrono::steady_clock::time_point compile_start{};
    uint32_t pending_pc=0;
    bool pending=false,known_write=false,running=false,device_halted=false;
    bool observation_service=false;
    // The last run that ended on a status read, for nds_arm9_native_polling().
    struct Poll {
        std::array<uint32_t,16> registers{};
        uint32_t cpsr=0,address=0;
        uint64_t entry=0,instructions=0;
        bool operator==(const Poll& b) const {return registers==b.registers&&cpsr==b.cpsr&&address==b.address;}
    } poll;
    uint32_t poll_address=0;
    bool polling=false;
    uint64_t poll_skips=0;
    uint64_t math_reads=0,math_writes=0,irq_control_writes=0,irq_observation_exits=0;
#if defined(NDS_NATIVE_PUBLISHED_STORES)
    std::unique_ptr<NdsNativeStorePages<Dynarmic::PublishedMemoryWrites::Page>> store_pages;
    Dynarmic::PublishedMemoryWrites store_publication{};
    uint64_t store_mapping_generation=~uint64_t{0},published_store_transactions=0;
    uint8_t stores_enabled=0;
    void refresh_stores() {
        if(store_pages&&store_mapping_generation!=g_busf_mapping_generation) {
            store_pages->refresh(store_protected_pages);
            store_mapping_generation=g_busf_mapping_generation;
        }
    }
#endif
    void watch_code(const uint32_t* generation,const uint8_t* data,uint32_t address,unsigned offset,uint32_t word) {
#if defined(NDS_NATIVE_PUBLISHED_STORES)
        if(!watches.contains(generation))protect_store_page(generation);
#endif
        watches.add(generation,data,address,offset,word);
    }
    struct Running {
        Native& owner;
        explicit Running(Native& owner):owner(owner) {owner.running=true;owner.device_halted=false;}
        ~Running() {
            owner.running=false;
#if defined(NDS_NATIVE_PUBLISHED_STORES)
            owner.stores_enabled=0;
#endif
        }
    };
    Cp15State mapping{};
    uint64_t code_mapping_generation=~uint64_t(0);
    using ReadPages=std::array<uint8_t*,Dynarmic::A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>;
    std::unique_ptr<ReadPages> read_pages;
    uint64_t read_mapping_generation=~uint64_t(0),read_sites=0,read_callbacks=0;
    uint64_t data_coalesced=0,gx_coalesced=0,gx_boundary_handoffs=0,slow_reads=0,slow_writes=0;
    uint64_t arithmetic_cap_splits=0;
    void refresh_reads() {
        if(!read_pages||read_mapping_generation==g_busf_mapping_generation)return;
        read_pages->fill(nullptr);
        const auto add=[&](uint64_t first,uint64_t limit) {
            for(uint64_t a=first&~uint64_t(4095);a<limit&&a<0x100000000ull;a+=4096) {
                const auto page=NdsNativeRam::page(uint32_t(a));
                if(page)(*read_pages)[a>>12]=page.window->data+page.offset;
            }
        };
        add(0x02000000u,0x04000000u);
        if(cpu==NDS_ARM9) {
            add(0,g_busf_itcm_limit);add(g_busf_dtcm_base,uint64_t(g_busf_dtcm_base)+g_busf_dtcm_limit);
        }
        read_mapping_generation=g_busf_mapping_generation;
    }
    bool direct_read_instruction(uint64_t descriptor) {
        const Dynarmic::A32::LocationDescriptor location{Dynarmic::IR::LocationDescriptor{descriptor}};
        const auto i=decode(location.TFlag(),location.PC());
        // Width-correct reads share one mapping and alias lifetime. Unsigned
        // halfwords align/rotate in IR; odd signed halves and unaligned words
        // retain callbacks through the SDK's alignment guard.
        const bool ordinary=i.op==armv4t::IrOp::LDR||i.op==armv4t::IrOp::LDRB||i.op==armv4t::IrOp::LDM||
            i.op==armv4t::IrOp::LDRH||i.op==armv4t::IrOp::LDRSH||i.op==armv4t::IrOp::LDRSB;
        if(ordinary)++read_sites;
        return ordinary;
    }
    bool direct_write_instruction(uint64_t descriptor) {
        const Dynarmic::A32::LocationDescriptor location{Dynarmic::IR::LocationDescriptor{descriptor}};
        const auto i=decode(location.TFlag(),location.PC());
        return i.op==armv4t::IrOp::STR||i.op==armv4t::IrOp::STRB||
            i.op==armv4t::IrOp::STRH||i.op==armv4t::IrOp::STM;
    }
    explicit Native(NdsCpu cpu):cpu(cpu) {
        observation_service=cpu==NDS_ARM9&&nds_arm9_observation_service();
        Dynarmic::A32::UserConfig conf;
        conf.callbacks=this;conf.arch_version=cpu==NDS_ARM9?Dynarmic::A32::ArchVersion::v5TE:Dynarmic::A32::ArchVersion::v4T;
#if defined(NDS_NATIVE_CONTROL) || defined(NDS_ARM9_OBSERVATION_SERVICE)
        if(cpu==NDS_ARM9&&controls())
            conf.coprocessors[15]=std::make_shared<NdsNativeCacheMaintenance>(observation_service);
#endif
#if defined(NDS_ARM9_OBSERVATION_SERVICE)
        if(observation_service) {
            // Linked retirement blocks stay native. Only slow actual-I/O
            // callbacks publish their live prefix; ordinary RAM callbacks
            // and direct page accesses retain their existing path.
            conf.memory_access_tick_prefix=[](uint64_t block,uint64_t access) {
                const Dynarmic::A32::LocationDescriptor first{Dynarmic::IR::LocationDescriptor{block}};
                const Dynarmic::A32::LocationDescriptor at{Dynarmic::IR::LocationDescriptor{access}};
                return uint64_t(uint32_t(at.PC()-first.PC()))/(at.TFlag()?2u:4u);
            };
            conf.memory_tick_address_mask=0xFF000000u;
            conf.memory_tick_address_value=0x04000000u;
#if defined(NDS_OFFLINE_ARM7)
            // Mutable PCM is observed before actual RAM callback stores.
            // Direct read pages still bypass callback timing entirely.
            if (nds_offline_arm7_selected()) {
                conf.memory_tick_address_mask=0;
                conf.memory_tick_address_value=0;
            }
#endif
            conf.enable_native_cpsr_control=true;
        }
#endif
        conf.code_cache_size=32*1024*1024;
        // Normal bus callbacks use address/value arguments, current PC and
        // control state. General registers/flags are canonical at Run return.
        conf.optimizations=Dynarmic::all_safe_optimizations;
        if(nds_native_options().reads) {
            read_pages=std::make_unique<ReadPages>();read_pages->fill(nullptr);
            conf.page_table=read_pages.get();conf.page_table_read_only=true;
            conf.page_table_read_filter=[this](uint64_t location){return direct_read_instruction(location);};
            conf.detect_misaligned_access_via_page_table=16|32|64;
        }
#if defined(NDS_NATIVE_PUBLISHED_STORES)
        if(published_stores()) {
            store_pages=std::make_unique<NdsNativeStorePages<Dynarmic::PublishedMemoryWrites::Page>>();
            store_publication={store_pages->data(),&stores_enabled,
                runtime_native_store_epoch(),&published_store_transactions};
            conf.published_memory_writes=&store_publication;
            conf.published_write_filter=[this](uint64_t location){return direct_write_instruction(location);};
        }
#endif
        jit=std::make_unique<Dynarmic::A32::Jit>(conf);
        registers=&jit->Regs();extensions=&jit->ExtRegs();mapping=g_cp15;
    }
    void clear(unsigned cause=2) {
        jit->ClearCache();watches.clear();compiled_locations.clear();++invalidations;
        requested_cache_invalidation=true;
        if(cause==0)++mapping_clears;else if(cause==1)++cp15_clears;else ++restore_clears;
#if defined(NDS_NATIVE_PUBLISHED_STORES)
        store_mapping_generation=~uint64_t{0};stores_enabled=0;
#endif
#if defined(NDS_MKDS_PERFORMANCE)
        reset_preparation();
#endif
    }
#if defined(NDS_MKDS_PERFORMANCE)
    void reset_preparation() {
        preparation_progress.fill({});preparation_cursor=0;
        preparation_full=false;preparation_done=false;
    }
#endif
    void publish() {
        std::copy(registers->begin(),registers->end(),g_cpu.R);g_cpu.cpsr=jit->Cpsr();
    }
    std::optional<uint32_t> code(uint32_t addr,bool watch) {
        if(ram_transactions()) {
            const NdsNativeRam view=NdsNativeRam::map<uint32_t>(addr);
            if(!view||!view.has_provenance<uint32_t>())return std::nullopt;
            const uint32_t word=view.read<uint32_t>();
            if(watch)watch_code(view.generation(),view.window->data+(view.offset&~4095u),addr,view.offset&4095u,word);
            return word;
        }
        uint32_t off=0;const auto* win=nds_busf_classify(addr,&off);
        // No speculative execution from MMIO, ROM or unmapped bytes. Native
        // BIOS/C helpers and remaining executable regions retain their backend.
        if(!win||!win->data||!win->gen||uint64_t(off)+4>uint64_t(win->mask)+1||
           !bus_range_has_write_provenance(addr,4))return std::nullopt;
        uint32_t value;std::memcpy(&value,win->data+off,4);
        if(watch) {
            const uint32_t* generation=win->gen+(off>>12);
            watch_code(generation,win->data+(off&~4095u),addr,off&4095u,value);
        }
        return value;
    }
    std::optional<uint32_t> MemoryReadCode(uint32_t addr) override {return code(addr,true);}
    void PreCodeTranslationHook(bool thumb, uint32_t pc,
                                Dynarmic::A32::IREmitter& ir) override {
        if (thumb && decode(true, pc).op == armv4t::IrOp::BL_prefix) {
            // The pinned SDK's default GetTicksForCode charges BL/BLX pairs
            // once. AOT and Tier 3 execute/count their two Thumb halfwords.
            // S1 is host-private metadata (DS CPUs have no VFP); count the
            // extra halfword on execution, never on translation. Keep SDK
            // ticks and all guest scheduling/observation timing unchanged.
            const Dynarmic::IR::U32 pairs{
                ir.GetExtendedRegister(Dynarmic::A32::ExtReg::S1)};
            ir.SetExtendedRegister(Dynarmic::A32::ExtReg::S1,
                                   ir.Add(pairs, ir.Imm32(1)));
        }
    }
    armv4t::Instr decode(bool thumb,uint32_t pc) {
        auto word=code(pc&~3u,false);
        if(!word)return {};
        return thumb?armv4t::ThumbDecoder::decode(uint16_t(*word>>((pc&2)*8)),pc):armv4t::ArmDecoder::decode(*word,pc);
    }
    static bool memory(const armv4t::Instr& i) {
        using Op=armv4t::IrOp;
        return (i.op>=Op::LDR&&i.op<=Op::STM)||i.op==Op::SWP||i.op==Op::SWPB;
    }
    // Instructions in the loop around the read that ends just before pc, or 0
    // if anything in it does more than work on registers.
    unsigned poll_loop(uint32_t pc,bool thumb) {
        using Op=armv4t::IrOp;
        constexpr unsigned longest=16;
        const uint32_t width=thumb?2:4,read=pc-width;
        const auto plain=[&](uint32_t at) {
            const auto i=decode(thumb,at);
            return !i.is_undefined&&!i.is_pc_writing&&i.op>=Op::AND&&i.op<=Op::MVN;
        };
        uint32_t at=pc;
        while(at-pc<longest*width&&plain(at))at+=width;
        const auto back=decode(thumb,at);
        if(back.is_undefined||back.op!=Op::B||back.branch_target>read||at-back.branch_target>=longest*width)return 0;
        for(uint32_t before=back.branch_target;before<read;before+=width)if(!plain(before))return 0;
        const auto load=decode(thumb,read);
        if(load.op!=Op::LDR&&load.op!=Op::LDRH&&load.op!=Op::LDRB)return 0;
        return (at-back.branch_target)/width+1;
    }
    // After a run. One turn of such a loop that brought every register back
    // will do so again for as long as the register read keeps its value.
    void observe_poll() {
        polling=false;
        if(!poll_address||pending)return;
        Poll now{*registers,jit->Cpsr(),poll_address,entries,instructions};
        const bool thumb=(now.cpsr&CPSR_T_BIT)!=0;
        polling=now==poll&&now.entry==poll.entry+1&&
            now.instructions-poll.instructions==poll_loop(now.registers[15],thumb);
        poll=now;
    }
    bool controls() const {
#if defined(NDS_NATIVE_CONTROL)
        return true;
#else
        return observation_service;
#endif
    }
    bool floor(const armv4t::Instr& i,bool thumb) {
        using Op=armv4t::IrOp;
#if defined(NDS_NATIVE_CONTROL) || defined(NDS_ARM9_OBSERVATION_SERVICE)
        if(controls()&&!i.is_undefined) {
            if(i.op==Op::MRS&&!i.psr.spsr&&i.rd<15)return false;
            if(i.op==Op::MSR&&!i.psr.spsr&&i.psr.mask==8)return false;
            if(observation_service&&i.op==Op::MSR&&!i.psr.spsr&&i.psr.mask==1)return false;
            if(cpu==NDS_ARM7&&i.op==Op::MUL&&!thumb&&!i.set_flags&&i.rd<15)return false;
            if(cpu==NDS_ARM9&&i.op==Op::MCR&&nds_native_stateless_cache_encoding(i.raw,observation_service))return false;
        }
#else
        (void)thumb;
#endif
        // ARM7's destroyed Thumb MUL carry is modeled by the faithful step.
        // Keep ARMv5-only operations there too, including undefined encodings.
        if(cpu==NDS_ARM7&&(i.op==Op::MUL||i.op==Op::CLZ||i.op==Op::BLX_reg||i.op==Op::BLX_imm))return true;
        // Exception returns/banked accesses remain in the faithful runtime.
        if(i.op==Op::MRS||i.op==Op::MSR||i.op==Op::MCR||i.op==Op::MRC||i.op==Op::CDP||
           i.op==Op::SWI||i.op==Op::SWP||i.op==Op::SWPB||
           i.op==Op::LDRD||i.op==Op::STRD||i.op==Op::BL_suffix||i.is_undefined)return true;
        if((i.op==Op::LDM||i.op==Op::STM)&&(i.block.s_bit||
           (i.block.writeback&&(i.block.reg_list&(1u<<i.block.rn)))))return true;
        if(memory(i)&&i.rd==15)return true;
        if(i.is_pc_writing&&(memory(i)||i.set_flags))return true;
        return false;
    }
    bool PreCodeReadHook(bool thumb,uint32_t pc,Dynarmic::A32::IREmitter& ir) override {
        const uint32_t start=Dynarmic::A32::LocationDescriptor{ir.block.Location()}.PC();
        if(pc==start) {
            ++compiled_blocks;
            if(running&&compile_start==std::chrono::steady_clock::time_point{})compile_start=std::chrono::steady_clock::now();
        }
        if(pc==start&&compilation_census()) {
            const uint64_t location=ir.block.Location().Value();
            if(compiled_locations.contains(location))++recompiled_blocks;
            else if(compiled_locations.size()<65536)compiled_locations.insert(location);
            else ++compile_census_dropped;
        }
        const unsigned width=thumb?2:4;
        if(pc!=start&&(pc-start>=nds_native_block_limit(nds_native_options().blocks)*width||memory(decode(thumb,pc-width)))) {
            if(pc-start>=nds_native_block_limit(nds_native_options().blocks)*width)++arithmetic_cap_splits;
            const auto previous=decode(thumb,pc-width);
            nds_arm9_finish_memory(ir,previous.op==armv4t::IrOp::LDM?NdsArm9ReadKind::BlockWord:NdsArm9ReadKind::Word);
            ir.BranchWritePC(ir.Imm32(pc));
            ir.SetTerm(Dynarmic::IR::Term::CheckHalt{Dynarmic::IR::Term::LinkBlock{ir.current_location}});
            return false;
        }
        const auto bytes=code(pc&~3u,false);
        bool native_encoding=bool(bytes);
        if(bytes&&thumb) {
            const uint16_t first=uint16_t(*bytes>>((pc&2u)*8u));
            if(first>=0xe800u) {
                // ARMv5 has only BL/BLX pairs here. A suffix can be a real
                // resume PC from faithful execution; newer Thumb32 decoding
                // must not consume it together with the following instruction.
                const auto next=code((pc+2)&~3u,false);
                const uint16_t second=next?uint16_t(*next>>(((pc+2)&2u)*8u)):0;
                native_encoding=nds_arm9_thumb_native_encoding(first,second,bool(next));
            }
        }
        if(bytes&&!thumb&&(*bytes&0x0c000000u)==0x0c000000u)native_encoding=false;
#if defined(NDS_NATIVE_CONTROL) || defined(NDS_ARM9_OBSERVATION_SERVICE)
        if(bytes&&!thumb&&cpu==NDS_ARM9&&controls()&&nds_native_stateless_cache_encoding(*bytes,observation_service))native_encoding=true;
#endif
        if(!native_encoding||floor(decode(thumb,pc),thumb)||nds_native_service_entry(cpu,pc,thumb)) {
            ir.SetTerm(Dynarmic::IR::Term::Interpret{ir.current_location});return false;
        }
        return true;
    }
    bool ram(uint32_t addr,unsigned width) {
        uint32_t off=0;const auto* w=nds_busf_classify(addr,&off);
        return w&&w->data&&uint64_t(off)+width<=uint64_t(w->mask)+1;
    }
    void context() {
        g_cpu.R[15]=(*registers)[15];
        g_cpu.cpsr=(g_cpu.cpsr&~0xffu)|(jit->Cpsr()&0xffu);
    }
    void device() {
        context();++devices;jit->HaltExecution();device_halted=true;
    }
    void read_boundary(uint32_t a,unsigned width) {
        if(ram(a,width))return;
        if(census_enabled)census(read_census,access_key(a));
        ++slow_reads;
        if(nds_native_options().data&&nds_native_plain_video(a,width)) {context();++data_coalesced;}
        else device();
    }
    template<class T> T read(uint32_t a) {
        if(ram_transactions()&&!g_runtime_deep_trace) {
            const NdsNativeRam view=NdsNativeRam::map<T>(a);
            if(view)return view.read<T>();
        }
        if(observation_service&&nds_io_native_math_address(a,sizeof(T))) {
            context();uint32_t value{};
            if(nds_io_native_math_read(a,sizeof(T),g_runtime_cycles,&value)) {
                ++math_reads;++slow_reads;
                if(census_enabled)census(read_census,access_key(a));
                return T(value);
            }
        }
        read_boundary(a,sizeof(T));
        // DISPSTAT, VCOUNT and GXSTAT change only at events of the scheduler.
        if((a&~3u)==0x04000004u||(a&~3u)==0x04000600u)poll_address=a;
        if constexpr(sizeof(T)==1)return bus_read_u8(a);
        if constexpr(sizeof(T)==2)return bus_read_u16(a);
        if constexpr(sizeof(T)==4)return bus_read_u32(a);
    }
    uint8_t MemoryRead8(uint32_t a) override {++read_callbacks;return read<uint8_t>(a);}
    uint16_t MemoryRead16(uint32_t a) override {
        ++read_callbacks;
        if(NdsArm9ReadKind((*extensions)[0])==NdsArm9ReadKind::HalfSigned&&(a&1u)) {
            const uint32_t value=read<uint8_t>(a);
            return uint16_t((value^0x80u)-0x80u);
        }
        return read<uint16_t>(a&~1u);
    }
    uint32_t MemoryRead32(uint32_t a) override {
        ++read_callbacks;
        const auto kind=NdsArm9ReadKind((*extensions)[0]);
        const uint32_t value=read<uint32_t>(a&~3u);
        if(kind==NdsArm9ReadKind::BlockWord)return value;
        return std::rotr(value,int((a&3)*8));
    }
    uint64_t MemoryRead64(uint32_t a) override {return uint64_t(MemoryRead32(a))|uint64_t(MemoryRead32(a+4))<<32;}
    template<class T> void write(uint32_t a,T value) {
        constexpr unsigned width=sizeof(T);
        a&=~(width-1u);
        if(observation_service&&nds_io_native_math_address(a,width)) {
            context();
            if(nds_io_native_math_write(a,uint32_t(value),width,g_runtime_cycles)) {
                ++math_writes;++slow_writes;
                if(census_enabled)census(write_census,access_key(a));
                return;
            }
        }
        const NdsNativeRam view=ram_transactions()?NdsNativeRam::map<T>(a):NdsNativeRam{};
        uint32_t off=0;
        const auto* w=view?view.window:nds_busf_classify(a,&off);
        if(view)off=view.offset;
        const uint32_t* generation=w&&w->data&&w->gen? w->gen+(off>>12):nullptr;
        const bool ordinary_ram=bool(view)||ram(a,width);
#if defined(NDS_NATIVE_3D)
        const bool batch_gx=!ordinary_ram&&nds_native_gx_command(a,width);
#else
        const bool batch_gx=!ordinary_ram&&nds_native_options().gx&&nds_native_gx_command(a,width);
#endif
        const bool batch_data=!ordinary_ram&&nds_native_options().data&&nds_native_plain_video(a,width);
        if(!ordinary_ram) {
            if(census_enabled)census(write_census,access_key(a));
            ++slow_writes;
            if(!batch_gx&&nds_native_gx_command(a,width))++gx_boundary_handoffs;
            if(batch_gx||batch_data)context();else device();
        } else {g_cpu.R[15]=(*registers)[15];g_cpu.R[14]=(*registers)[14];}
        // Only this inline RAM store is covered by the exact generation test
        // below. I/O may invoke another bus master, whose writes must stay visible.
        {
            known_write=ordinary_ram;
            if(view&&!g_runtime_deep_trace)view.write(a,value);
            else if constexpr(width==4)bus_write_u32(a,value);
            else if constexpr(width==2)bus_write_u16(a,value);
            else bus_write_u8(a,value);
            known_write=false;
        }
        if(batch_data)++data_coalesced;
        if(batch_gx) {
            // Native geometry accepts the input directly; the reference batch
            // uses its FIFO. Both synchronize on actual observable effects.
            ++gx_coalesced;
            if(nds_gxfifo_stalled()||nds_dma_cpu_stalled(0)||nds_cpu_halted(0)||
               g_nds_irq_pending_cache[0]||nds_event_break_hit()||nds_slice_over()) {
                ++gx_boundary_handoffs;device();
            }
        }
        if(generation&&watches.contains(generation)) {
            const auto changed=watches.written(generation,off&4095u,width,
                [this](uint32_t address,size_t bytes){invalidate_range(address,bytes);});
            note_write(changed,a&~4095u);
        }
    }
    void MemoryWrite8(uint32_t a,uint8_t v) override {write(a,v);}
    void MemoryWrite16(uint32_t a,uint16_t v) override {write(a,v);}
    void MemoryWrite32(uint32_t a,uint32_t v) override {write(a,v);}
    void MemoryWrite64(uint32_t a,uint64_t v) override {write(a,uint32_t(v));write(a+4,uint32_t(v>>32));}
    void InterpreterFallback(uint32_t pc,size_t n) override {
        pending=true;pending_pc=pc;floors+=n;
        if(census_enabled)floor_census[(uint64_t(pc)<<1)|((jit->Cpsr()&CPSR_T_BIT)?1u:0u)]+=n;
        jit->HaltExecution();
    }
    void CallSVC(uint32_t) override {pending=true;pending_pc=jit->Regs()[15];jit->HaltExecution();}
    void ExceptionRaised(uint32_t pc,Dynarmic::A32::Exception) override {pending=true;pending_pc=pc;jit->HaltExecution();}
#if defined(NDS_ARM9_OBSERVATION_SERVICE)
    Dynarmic::A32::CpsrControlWriteResult CpsrControlWrite(uint32_t,uint32_t current,uint32_t value) override {
        using Result=Dynarmic::A32::CpsrControlWriteResult;
        if(!observation_service)return Result::Unsupported;
        ++irq_control_writes;
        if((current&0x80u)&&!(value&0x80u)&&g_nds_irq_pending_cache[0]) {
            ++irq_observation_exits;++devices;device_halted=true;
            return Result::Observe;
        }
        return Result::Continue;
    }
#endif
    void AddTicks(uint64_t n) override {
        remaining=n<remaining?remaining-n:0;instructions+=n;g_insn_count[cpu]+=n;
        g_runtime_cycles+=n*cycles_per_instruction;
    }
    uint64_t GetTicksRemaining() override {
        if(!observation_service)return remaining;
        if(device_halted||g_runtime_cycles>=g_nds_fast_limit)return 0;
        // Preserve the original rendezvous budget while honoring a newly
        // shortened external deadline. One odd CPU tick still makes progress.
        return std::min(remaining,std::max<uint64_t>(1,(g_nds_fast_limit-g_runtime_cycles)/cycles_per_instruction));
    }
    void invalidate_range(uint32_t address,size_t bytes) {
        jit->InvalidateCacheRange(address,bytes);++range_invalidations;
        requested_cache_invalidation=true;
    }
    void note_write(uint64_t changed,uint32_t page=0) {
        record(changed,uint32_t(g_nds_active),g_cpu.R[15],page);
    }
    void validate_pages(const uint32_t* first,uint32_t count) {
        const uint64_t before=watches.checks;
        const uint64_t changed=watches.validate(first,count,
            [this](uint32_t address,size_t bytes){invalidate_range(address,bytes);});
        checks_by_cpu[g_nds_active==NDS_ARM7?1:0]+=watches.checks-before;
        note_write(changed,first?watches.address(first):0);
    }
    void validate_writes() {validate_pages(nullptr,0);}
    void flush_writes() {
        if(watches.take_pending()) {++write_batches;validate_writes();}
    }
    void unknown_write() {
        if(known_write)return;
        ++write_notifications;
        if(batched_writes()&&nds_arm9_can_defer_generation_check(running,device_halted)) {
            ++deferred_notifications;watches.defer();return;
        }
        validate_writes();
    }
};
std::unique_ptr<Native> natives[2];
#if defined(NDS_NATIVE_PUBLISHED_STORES)
void protect_store_page(const uint32_t* generation) {
    if(!store_protected_pages.insert(generation).second)return;
    for(auto& native:natives)
        if(native&&native->store_pages)native->store_pages->protect(generation);
}
#endif
bool supported_host() {
    static const bool supported=[] {
#if defined(_MSC_VER)
    int flags[4];__cpuid(flags,1);return (flags[2]&1)!=0;
#else
    unsigned a,b,c,d;return __get_cpuid(1,&a,&b,&c,&d)!=0&&(c&bit_SSE3)!=0;
#endif
    }();
    return supported;
}
}

bool nds_arm9_native_supported() { return supported_host(); }
std::string nds_arm9_native_invalidations_json() {
    std::string out="{\"cpus\":[";
    for(unsigned cpu=0;cpu<2;++cpu) {
        if(cpu)out+=",";
        const auto& n=natives[cpu];if(!n){out+="null";continue;}
        out+="{\"full_clears_mapping\":"+std::to_string(n->mapping_clears)+
            ",\"full_clears_cp15\":"+std::to_string(n->cp15_clears)+
            ",\"full_clears_restore\":"+std::to_string(n->restore_clears)+
            ",\"full_clears_capacity\":"+std::to_string(n->capacity_clears)+
            ",\"range_invalidations\":"+std::to_string(n->range_invalidations)+
            ",\"changed_code_words\":"+std::to_string(n->changed_code_words)+
            ",\"unchanged_code_writes\":"+std::to_string(n->unchanged_code_writes)+
            ",\"total_events\":"+std::to_string(n->write_cause_count)+",\"recent\":[";
        const uint64_t first=n->write_cause_count>n->write_causes.size()?n->write_cause_count-n->write_causes.size():0;
        for(uint64_t i=first;i<n->write_cause_count;++i) {
            if(i!=first)out+=",";
            const auto& c=n->write_causes[i%n->write_causes.size()];
            out+="{\"writer_cpu\":"+std::to_string(c.writer)+",\"writer_pc\":"+std::to_string(c.pc)+
                ",\"written_page_alias\":"+std::to_string(c.page)+",\"changed_code_words\":"+std::to_string(c.changed)+"}";
        }
        out+="]}";
    }
    return out+"]}";
}
void nds_arm9_native_counters(NdsNativeCounters (&out)[2]) {
    for(unsigned i=0;i<2;++i) {
        const auto& n=natives[i];
        out[i]=n?NdsNativeCounters{n->compiled_blocks,n->invalidations+n->capacity_clears,n->range_invalidations,
            n->entries,n->floors,n->compile_bearing_run_ns,n->sampled_run_ns,n->run_samples}:NdsNativeCounters{};
    }
}
bool nds_arm9_native_run() {
#if !defined(NDS_ARM7_NATIVE)
    if(g_nds_active!=NDS_ARM9)return false;
#endif
    if(!nds_performance_execution()||g_insn_hook_armed||
       g_runtime_deep_trace||(g_cpu.cpsr&0x200u)||runtime_deferred_cycles()!=0||!supported_host())return false;
    // A service whose full proof declined and has no generated entry must
    // retire its first instruction in the existing reference floor. Otherwise
    // native translation would stop at this same barrier and redispatch forever.
    if(nds_native_service_entry(g_nds_active,g_cpu.R[15],(g_cpu.cpsr&CPSR_T_BIT)!=0))return false;
    const auto entry=ram_transactions()?NdsNativeRam::map<uint32_t>(g_cpu.R[15]):NdsNativeRam{};
    if(entry) {
        if(!entry.has_provenance<uint32_t>())return false;
    } else {
        // Includes unaligned Thumb entries: preserve the original four-byte
        // admission rule rather than borrowing provenance from adjacent code.
        uint32_t off=0;const auto* w=nds_busf_classify(g_cpu.R[15],&off);
        if(!w||!w->data||!bus_range_has_write_provenance(g_cpu.R[15],4))return false;
    }
    const uint32_t before_poll=g_cpu.R[15];
    runtime_tick(0);
    if(runtime_unwinding()||runtime_should_yield())return true;
    if(g_cpu.R[15]!=before_poll)return true;
    if(g_nds_fast_limit<=g_runtime_cycles)return false;
    auto& native=natives[g_nds_active];
    if(!native)native=std::make_unique<Native>(g_nds_active);
    auto& n=*native;
    if(n.code_mapping_generation!=g_busf_mapping_generation) {
        n.clear(0);n.code_mapping_generation=g_busf_mapping_generation;
    }
    if(n.mapping.control!=g_cp15.control||n.mapping.itcm_size!=g_cp15.itcm_size||
       n.mapping.dtcm_base!=g_cp15.dtcm_base||n.mapping.dtcm_size!=g_cp15.dtcm_size) {
        n.clear(1);n.mapping=g_cp15;
    }
    n.refresh_reads();
    n.flush_writes(); // No cached native instruction executes before validation.
#if defined(NDS_NATIVE_PUBLISHED_STORES)
    n.refresh_stores();
#endif
    runtime_call_stack_restore(nullptr,0);
    std::copy(std::begin(g_cpu.R),std::end(g_cpu.R),n.registers->begin());n.jit->SetCpsr(g_cpu.cpsr);
    n.jit->ClearHalt(Dynarmic::HaltReason::UserDefined1|Dynarmic::HaltReason::MemoryAbort);
    n.remaining=std::max<uint64_t>(1,(g_nds_fast_limit-g_runtime_cycles)/cycles_per_instruction);
    n.pending=false;++n.entries;n.poll_address=0;
    n.census(n.entry_census,(uint64_t(g_cpu.R[15])<<1)|((g_cpu.cpsr&CPSR_T_BIT)?1u:0u));
    if(diagnostic()&&n.entries<=32)std::fprintf(stderr,"[arm9-native] enter %llu pc=%08x cycles=%llu limit=%llu budget=%llu\n",
        static_cast<unsigned long long>(n.entries),g_cpu.R[15],g_runtime_cycles,g_nds_fast_limit,static_cast<unsigned long long>(n.remaining));
#if defined(NDS_NATIVE_PUBLISHED_STORES)
    n.stores_enabled=uint8_t(n.store_pages&&runtime_native_store_window());
#endif
    // Reset only our host-private per-Run halfword count. SDK callback ticks
    // already cover executed block prefixes, including MMIO observation exits
    // and the failed-CPSR-admission refund; neither is counted a second time.
    (*n.extensions)[1] = 0;
    const uint64_t cache_epoch=n.jit->CodeCacheGeneration();
    const uint64_t requested_on_entry=n.requested_cache_invalidation?1:0;
    n.requested_cache_invalidation=false;
    // Sample the actual executor separately from scheduler/register bookkeeping.
    // Compile-bearing samples are excluded; this answers the sound-port size gate.
    const bool sample_run=(n.entries%61u)==0;
    const auto run_start=sample_run?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    const uint64_t blocks_before=n.compiled_blocks;
    {
        struct CountRetired {
            Native& native;
            uint64_t before;
            ~CountRetired() {
                nds_instruction_share_note_jit(native.cpu, native.instructions - before);
                nds_instruction_share_note_thumb_pairs(native.cpu, (*native.extensions)[1]);
            }
        } counted{n, n.instructions};
        Native::Running running(n);
        n.jit->Run();
    }
    if(sample_run&&n.compiled_blocks==blocks_before) {
        n.sampled_run_ns+=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-run_start).count());
        ++n.run_samples;
    }
    const uint64_t requested_on_exit=n.requested_cache_invalidation?1:0;
    n.requested_cache_invalidation=false;
    const uint64_t cache_changes=n.jit->CodeCacheGeneration()-cache_epoch;
    if(cache_changes>requested_on_entry+requested_on_exit)
        n.capacity_clears+=cache_changes-requested_on_entry-requested_on_exit;
    if(n.compile_start!=std::chrono::steady_clock::time_point{}) {
        n.compile_bearing_run_ns+=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-n.compile_start).count());
        n.compile_start={};
    }
    n.publish();n.flush_writes();n.observe_poll();
    if(diagnostic()&&n.entries<=32)std::fprintf(stderr,"[arm9-native] leave pc=%08x cycles=%llu pending=%u floorpc=%08x\n",
        g_cpu.R[15],g_runtime_cycles,unsigned(n.pending),n.pending_pc);
    if(n.pending&&!runtime_should_yield()) {
        g_cpu.R[15]=n.pending_pc;
        const bool thumb=(g_cpu.cpsr&CPSR_T_BIT)!=0;
        if(nds_native_service_entry(g_nds_active,n.pending_pc,thumb))
            runtime_dispatch(n.pending_pc | unsigned(thumb));
        else tier3_step_one(n.pending_pc);
    }
    runtime_tick(0);
    return true;
}
bool nds_arm9_native_polling() {
    const auto& n=natives[NDS_ARM9];
    // Something else may have run since, such as an interrupt handler.
    if(!n||!n->polling||g_cpu.cpsr!=n->poll.cpsr||
       !std::equal(n->poll.registers.begin(),n->poll.registers.end(),g_cpu.R))return false;
    n->polling=false;++n->poll_skips;
    // The turn after the event counts as the next one.
    n->poll.entry=n->entries;n->poll.instructions=n->instructions;
    return true;
}
// Addressless/legacy publications remain conservative. Normal writes from every
// bus master use the physical-page entry below, including AOT/BIOS and DMA.
void nds_arm9_native_note_write() {
    for(auto& n:natives)if(n)n->unknown_write();
}
void nds_arm9_native_note_write_pages(const uint32_t* first,uint32_t count) {
#if defined(NDS_NATIVE_PRECISE_WRITES)
    // A native writer still performs its existing immediate post-store check.
    // Nested I/O/DMA has no known_write proof and publishes to both CPUs.
    const auto& active=natives[g_nds_active];
    const int writer=active&&active->known_write?int(g_nds_active):-1;
    if(nds_arm9_notify_write_pages(first,count,natives,writer))return;
#else
    (void)first;(void)count;
#endif
    nds_arm9_native_note_write();
}
void nds_arm9_native_flush_writes() {for(auto& n:natives)if(n)n->flush_writes();}
void nds_arm7_native_release() { natives[NDS_ARM7].reset(); }
void nds_arm9_native_clear() {
#if defined(NDS_NATIVE_PUBLISHED_STORES)
    store_protected_pages.clear();
#endif
    for(auto& n:natives)if(n)n->clear();
}
void nds_arm9_native_prepare_initialize(const std::string& rom_sha1) {
#if defined(NDS_MKDS_PERFORMANCE)
    preparation_selected=rom_sha1=="691e00d9a5dd80b04f80cc7559503e8b06848785";
#else
    (void)rom_sha1;
#endif
}
bool nds_arm9_native_prepare_idle(uint32_t budget_us) {
#if defined(NDS_MKDS_PERFORMANCE)
    if(!budget_us||!preparation_enabled()||!nds_performance_execution()||!natives[NDS_ARM9])return false;
    auto& n=*natives[NDS_ARM9];
    if(n.running||n.code_mapping_generation!=g_busf_mapping_generation||
       n.mapping.control!=g_cp15.control||n.mapping.itcm_size!=g_cp15.itcm_size||
       n.mapping.dtcm_base!=g_cp15.dtcm_base||n.mapping.dtcm_size!=g_cp15.dtcm_size)return false;
    const auto epoch=n.jit->CodeCacheGeneration();
    if(n.preparation_epoch!=epoch) {n.reset_preparation();n.preparation_epoch=epoch;}
    if(n.preparation_full||n.preparation_done)return false;
    using Clock=std::chrono::steady_clock;
    const auto begin=Clock::now();
    const auto deadline=begin+std::chrono::microseconds(std::min(budget_us,500000u));
    // Only code reads/classification run here. Do not switch scheduler slots or
    // copy register files; restore the bus's CPU selector before returning.
    struct CpuView {
        NdsCpu old=g_nds_active;
        CpuView() {g_nds_active=NDS_ARM9;}
        ~CpuView() {g_nds_active=old;}
    } view;
    n.flush_writes();n.refresh_reads();
    bool worked=false;
    std::array<uint8_t,4096> bytes;
    for(size_t visited=0;visited<std::size(preparation_pages)&&Clock::now()<deadline;) {
        const auto& page=preparation_pages[n.preparation_cursor];
        auto& progress=n.preparation_progress[n.preparation_cursor];
        uint32_t offset=0;
        const auto* window=nds_busf_classify(page.address,&offset);
        if(window&&window->data&&window->gen&&uint64_t(offset)+bytes.size()<=uint64_t(window->mask)+1) {
            const uint32_t* generation=window->gen+(offset>>12);
            if(!progress.checked||progress.generation!=generation||progress.value!=*generation) {
                progress={generation,*generation,page.first,true,false};
                std::memcpy(bytes.data(),window->data+offset,bytes.size());
                progress.matched=gba::sha1(bytes.data(),bytes.size()).hex()==page.sha1;
                if(!progress.matched) {
                    ++n.preparation_mismatches;progress.next=page.end;
                }
            }
            for(;progress.next<page.end&&Clock::now()<deadline;++progress.next) {
                const uint64_t location=preparation_locations[progress.next];
                // Hints never confer executable provenance. The ordinary code
                // reader and its physical-page watches qualify the live image.
                if(!n.code(uint32_t(location)&~3u,false)) {progress.matched=false;continue;}
                const bool prepared=n.jit->PrepareBlock(location);
                n.requested_cache_invalidation=false; // PrepareBlock processes pending cache work too.
                if(!prepared) {n.preparation_full=true;break;}
                n.preparation_epoch=n.jit->CodeCacheGeneration();
                ++n.preparation_requests;worked=true;
            }
            if(progress.next<page.end)break;
        }
        n.preparation_cursor=(n.preparation_cursor+1)%std::size(preparation_pages);
        ++visited;
    }
    n.preparation_done=true;
    for(size_t i=0;i<std::size(preparation_pages);++i) {
        const auto& p=n.preparation_progress[i];
        if(!p.matched||p.next<preparation_pages[i].end) {n.preparation_done=false;break;}
    }
    const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-begin).count();
    n.preparation_ns+=uint64_t(ns);n.preparation_max_ns=std::max(n.preparation_max_ns,uint64_t(ns));
    return worked;
#else
    (void)budget_us;return false;
#endif
}
std::string nds_arm9_native_preparation_json() {
    std::string out="{\"available\":true,\"selected\":"+std::string(preparation_selected?"true":"false")+
        ",\"enabled\":"+(preparation_enabled()?"true":"false");
#if defined(NDS_MKDS_PERFORMANCE)
    out+=",\"seed_pages\":"+std::to_string(std::size(preparation_pages))+
        ",\"seed_locations\":"+std::to_string(std::size(preparation_locations));
    if(const auto& n=natives[NDS_ARM9])out+=",\"requests\":"+std::to_string(n->preparation_requests)+
        ",\"page_mismatches\":"+std::to_string(n->preparation_mismatches)+
        ",\"wall_work_ns\":"+std::to_string(n->preparation_ns)+
        ",\"max_call_ns\":"+std::to_string(n->preparation_max_ns)+
        ",\"complete\":"+(n->preparation_done?"true":"false")+
        ",\"cache_full\":"+(n->preparation_full?"true":"false");
#endif
    return out+"}";
}
void nds_arm9_native_census(bool enabled,bool reset) {
    census_enabled=enabled;
    if(reset)for(auto& n:natives)if(n) {
        n->floor_census.clear();n->entry_census.clear();n->read_census.clear();n->write_census.clear();n->census_dropped=0;
    }
}
std::string nds_arm9_native_compilation_json(bool reset) {
    if(reset)for(auto& native:natives)if(native) {
        // Reset diagnostics without discarding warmed executable code.
        native->compiled_locations.clear();native->compiled_blocks=0;
        native->recompiled_blocks=0;native->compile_census_dropped=0;
    }
    std::string out="{\"enabled\":"+std::string(compilation_census()?"true":"false");
    for(const auto cpu:{NDS_ARM9,NDS_ARM7}) {
        out+=cpu==NDS_ARM9?",\"arm9\":[":",\"arm7\":[";
        if(const auto& native=natives[cpu]) {
            std::vector<uint64_t> locations(native->compiled_locations.begin(),native->compiled_locations.end());
            std::sort(locations.begin(),locations.end());
            bool comma=false;
            for(const auto descriptor:locations) {
                const Dynarmic::A32::LocationDescriptor location{Dynarmic::IR::LocationDescriptor{descriptor}};
                if(comma)out+=",";
                comma=true;
                out+="{\"pc\":"+std::to_string(location.PC())+
                    ",\"thumb\":"+(location.TFlag()?"true":"false")+
                    ",\"descriptor\":\""+std::to_string(descriptor)+"\"}";
            }
        }
        out+="]";
    }
    return out+"}";
}
static std::string native_census_json(const Native* n,int cpu) {
    std::string out;
    const auto pcs=[&](const char* name,const auto& counts,bool instructions) {
        out+=std::string(",\"")+name+"\":[";bool comma=false;
        for(const auto& [key,hits]:counts) {
            const uint32_t pc=uint32_t(key>>1);const bool thumb=(key&1)!=0;
            if(comma)out+=",";
            comma=true;
            out+="{\"pc\":"+std::to_string(pc)+",\"thumb\":"+std::to_string(thumb)+",\"hits\":"+std::to_string(hits);
            if(instructions) {
                uint32_t word=0;const bool valid=bus_debug_copy(cpu,pc&~3u,reinterpret_cast<uint8_t*>(&word),4);
                out+=",\"bytes_valid\":"+std::string(valid?"true":"false");
                if(valid) {
                    const auto i=thumb?armv4t::ThumbDecoder::decode(uint16_t(word>>((pc&2)*8)),pc):armv4t::ArmDecoder::decode(word,pc);
                    out+=",\"word\":"+std::to_string(word)+",\"op\":"+std::to_string(unsigned(i.op));
                }
            }
            out+="}";
        }
        out+="]";
    };
    if(!n)return ",\"reference_census\":[],\"entry_census\":[],\"read_census\":[],\"write_census\":[]";
    pcs("reference_census",n->floor_census,true);pcs("entry_census",n->entry_census,false);
    for(const auto& pair:{std::pair{"read_census",&n->read_census},std::pair{"write_census",&n->write_census}}) {
        out+=std::string(",\"")+pair.first+"\":[";bool comma=false;
        for(const auto& [key,hits]:*pair.second) {
            if(comma)out+=",";
            comma=true;
            out+="{\"pc\":"+std::to_string(uint32_t(key>>32)&~1u)+",\"thumb\":"+std::to_string((key>>32)&1u)+
                ",\"address\":"+std::to_string(uint32_t(key))+",\"hits\":"+std::to_string(hits)+"}";
        }
        out+="]";
    }
    return out+",\"census_dropped\":"+std::to_string(n->census_dropped);
}
std::string nds_arm9_native_json() {
    const auto& native=natives[NDS_ARM9];
    uint64_t windows=0,fences=0;scheduler_performance_window_counts(&windows,&fences);
    std::string out="{\"ram_transactions\":"+std::string(ram_transactions()?"true":"false")+",\"available\":"+std::string(supported_host()?"true":"false")+
        ",\"published_stores\":"+(published_stores()?"true":"false")+
        ",\"diagnostic\":"+std::string(diagnostic()?"true":"false")+
        ",\"census_enabled\":"+std::string(census_enabled?"true":"false")+
        ",\"compile_census_enabled\":"+std::string(compilation_census()?"true":"false")+
        ",\"batched_writes\":"+std::string(batched_writes()?"true":"false")+
        ",\"direct_reads\":"+(nds_native_options().reads?"true":"false")+
        ",\"narrow_reads\":true"+
        ",\"long_blocks\":"+(nds_native_options().blocks?"true":"false")+
        ",\"data_handoffs\":"+(nds_native_options().data?"true":"false")+
        ",\"gx_batch\":"+(nds_native_options().gx?"true":"false")+
        ",\"event_windows\":"+(nds_native_options().events?"true":"false")+
        ",\"event_window_rounds\":"+std::to_string(windows)+
        ",\"event_window_fences\":"+std::to_string(fences)+
        ",\"cycles_per_instruction\":"+std::to_string(cycles_per_instruction);
    out+=",\"observation_service\":"+std::string(nds_arm9_observation_service()?"true":"false");
#if defined(NDS_NATIVE_PRECISE_WRITES)
    out+=",\"precise_ram_writes\":true,\"physical_write_publication\":true";
#else
    out+=",\"precise_ram_writes\":false,\"physical_write_publication\":false";
#endif
    if(native)out+=",\"entries\":"+std::to_string(native->entries)+
        ",\"math_reads\":"+std::to_string(native->math_reads)+
        ",\"math_writes\":"+std::to_string(native->math_writes)+
        ",\"irq_control_writes\":"+std::to_string(native->irq_control_writes)+
        ",\"irq_observation_exits\":"+std::to_string(native->irq_observation_exits)+
        ",\"read_callbacks\":"+std::to_string(native->read_callbacks)+
        ",\"arithmetic_cap_splits\":"+std::to_string(native->arithmetic_cap_splits)+
        ",\"direct_read_sites\":"+std::to_string(native->read_sites)+
        ",\"data_coalesced\":"+std::to_string(native->data_coalesced)+
        ",\"gx_coalesced\":"+std::to_string(native->gx_coalesced)+
        ",\"gx_boundary_handoffs\":"+std::to_string(native->gx_boundary_handoffs)+
        ",\"slow_reads\":"+std::to_string(native->slow_reads)+
        ",\"poll_skips\":"+std::to_string(native->poll_skips)+
        ",\"slow_writes\":"+std::to_string(native->slow_writes)+
        ",\"instructions\":"+std::to_string(native->instructions)+
        ",\"reference_stops\":"+std::to_string(native->floors)+
        ",\"device_handoffs\":"+std::to_string(native->devices)+
        ",\"invalidations\":"+std::to_string(native->invalidations)+
        ",\"compiled_blocks\":"+std::to_string(native->compiled_blocks)+
        ",\"recompiled_blocks\":"+std::to_string(native->recompiled_blocks)+
        ",\"compile_census_dropped\":"+std::to_string(native->compile_census_dropped)+
        ",\"unknown_write_checks\":"+std::to_string(native->watches.checks)+
        ",\"watched_pages\":"+std::to_string(native->watches.size())+
        ",\"write_notifications\":"+std::to_string(native->write_notifications)+
        ",\"deferred_notifications\":"+std::to_string(native->deferred_notifications)+
        ",\"write_batches\":"+std::to_string(native->write_batches)+
        ",\"precise_notifications\":"+std::to_string(native->precise_notifications)+
        ",\"precise_code_hits\":"+std::to_string(native->precise_code_hits)+
        ",\"write_checks_arm9\":"+std::to_string(native->checks_by_cpu[0])+
        ",\"write_checks_arm7\":"+std::to_string(native->checks_by_cpu[1]);
#if defined(NDS_NATIVE_PUBLISHED_STORES)
    if(native)out+=",\"published_store_transactions\":"+std::to_string(native->published_store_transactions);
#endif
    out+=native_census_json(native.get(),9);
    const auto& arm7=natives[NDS_ARM7];
    out+=",\"arm7\":{\"available\":";
#if defined(NDS_ARM7_NATIVE)
    out+=supported_host()?"true":"false";
#else
    out+="false";
#endif
    if(arm7)out+=",\"entries\":"+std::to_string(arm7->entries)+
        ",\"invalidations\":"+std::to_string(arm7->invalidations)+
        ",\"compiled_blocks\":"+std::to_string(arm7->compiled_blocks)+
        ",\"recompiled_blocks\":"+std::to_string(arm7->recompiled_blocks)+
        ",\"compile_census_dropped\":"+std::to_string(arm7->compile_census_dropped)+
        ",\"instructions\":"+std::to_string(arm7->instructions)+
        ",\"reference_stops\":"+std::to_string(arm7->floors)+
        ",\"device_handoffs\":"+std::to_string(arm7->devices)+
        ",\"watched_pages\":"+std::to_string(arm7->watches.size())+
        ",\"unknown_write_checks\":"+std::to_string(arm7->watches.checks);
#if defined(NDS_NATIVE_PUBLISHED_STORES)
    if(arm7)out+=",\"published_store_transactions\":"+std::to_string(arm7->published_store_transactions);
#endif
    out+=native_census_json(arm7.get(),7)+"}";
    return out+"}";
}
#endif
