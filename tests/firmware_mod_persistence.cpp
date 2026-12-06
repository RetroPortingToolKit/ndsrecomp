// Focused regression: real flash SPI, atomic files and shared mod guards.
// Only unrelated Wi-Fi notifications are replaced. No guest image is used.
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#ifndef NDS_TEST_IO_SOURCE
#define NDS_TEST_IO_SOURCE "../runner/src/io.cpp"
#endif
#include NDS_TEST_IO_SOURCE
#include "firmware_state.h"
#include "recomp_mod.h"

void nds_wifi_load_firmware(const uint8_t*, uint32_t) {}
void nds_wifi_rebind_firmware(const uint8_t*, uint32_t) {}
NdsCpu g_nds_active = NDS_ARM9;
unsigned long long g_runtime_cycles = 0;

namespace {
namespace fs=std::filesystem;
fs::path root, state_path;
std::vector<uint8_t> seed;
rmod_context* catalog=nullptr;
std::string image_hash;
int failures=0;

void require(bool ok,const char* message) {
    if(!ok)throw std::runtime_error(message);
}
std::vector<uint8_t> disk() {
    std::ifstream in(state_path,std::ios::binary);
    return {std::istreambuf_iterator<char>(in),std::istreambuf_iterator<char>()};
}
void reload() {
    std::vector<uint8_t> flash;std::string error;
    require(nds_firmware_state_load_or_seed(state_path.string(),seed,&flash,&error)!=NdsFirmwareStateLoadResult::Error,"load console flash");
    nds_io_load_firmware(flash.data(),static_cast<uint32_t>(flash.size()));
    nds_io_set_firmware_save_path(state_path.string().c_str());
}
void setup(const char* name) {
    if(catalog)rmod_destroy(catalog);
    auto dir=root/name;fs::create_directories(dir);state_path=dir/"firmware-state.bin";
    seed.resize(0x20000);
    for(size_t i=0;i<seed.size();++i)seed[i]=uint8_t(i*17+3);
    require(nds_battery_save_write_atomic(state_path.string(),seed.data(),seed.size(),nullptr),"seed flash");
    auto original=dir/"original.bin";
    require(nds_battery_save_write_atomic(original.string(),seed.data(),seed.size(),nullptr),"seed original");
    uint8_t hash[32]{};rmod_sha256_bytes(seed.data(),seed.size(),hash);
    const char* hex="0123456789abcdef";image_hash.clear();
    for(auto b:hash){image_hash+=hex[b>>4];image_hash+=hex[b&15];}
    catalog=rmod_create();
    require(catalog&&rmod_initialize(catalog,(dir/"mods").string().c_str(),"firmware-test",image_hash.c_str()),"initialize catalog");
    require(rmod_commit(catalog,original.string().c_str()),"commit original identity");
    reload();fw_release();
}
int apply(uint32_t offset,const std::vector<uint8_t>& expected,const std::vector<uint8_t>& value,bool fail_hook=false) {
    rmod_engine e{};e.game_id="firmware-test";e.original_image_sha256=image_hash.c_str();
    e.begin=[](void*){return 1;};
    e.read=[](void*,const char*,uint64_t a,uint8_t* p,size_t n){return int(nds_io_mod_firmware_read(uint32_t(a),p,uint32_t(n)));};
    e.write=[](void*,const char*,uint64_t a,const uint8_t* p,size_t n){return int(nds_io_mod_firmware_write(uint32_t(a),p,uint32_t(n)));};
    e.hook=[](void*,const char*){return 0;};e.finish=[](void*,int){};
    rmod_patch patch{"firmware",offset,expected.data(),value.data(),value.size()};
    rmod_hook hook{"forced-failure"};
    return rmod_apply(catalog,&patch,1,fail_hook?&hook:nullptr,fail_hook?1:0,&e,nullptr);
}
void spi(uint32_t offset,const std::vector<uint8_t>& data) {
    // The exact production FLASH command/CS-release path, including flush.
    fw_write(0x06);fw_release();
    fw_write(0x0a);fw_write(uint8_t(offset>>16));fw_write(uint8_t(offset>>8));fw_write(uint8_t(offset));
    for(auto byte:data)fw_write(byte);
    fw_release();
}
void check_case(const char* name,void(*fn)()) {
    try {setup(name);fn();std::printf("PASS %s\n",name);}
    catch(const std::exception& e){++failures;std::printf("FAIL %s: %s\n",name,e.what());}
}
std::vector<uint8_t> before(){return {seed.begin()+0x100,seed.begin()+0x104};}
const std::vector<uint8_t> patch{0xa1,0xb2,0xc3,0xd4};
void mod_flush() {
    require(apply(0x100,before(),patch)==1,"activate mod");
    require(nds_io_flush_firmware_save(),"flush active mod");
    require(disk()==seed,"mod bytes must not persist");
}
void exit_reload_reactivate() {
    require(apply(0x100,before(),patch)==1,"first activation");
    require(nds_io_flush_firmware_save(),"exit flush");reload();
    require(apply(0x100,before(),patch)==1,"expected-byte guard after reload");
}
void guest_spi() {
    spi(0x110,{0x91,0x92,0x93});auto expected=seed;
    expected[0x110]=0x91;expected[0x111]=0x92;expected[0x112]=0x93;
    require(disk()==expected,"guest bytes persist");reload();
    require(std::equal(expected.begin(),expected.end(),nds_firmware_bytes()),"guest bytes survive reload");
}
void mixed_page() {
    require(apply(0x100,before(),patch)==1,"activate mixed-page mod");
    const std::vector<uint8_t> payload{patch[0],0x55,seed[0x102],patch[3]};
    spi(0x100,payload);auto expected=seed;expected[0x101]=0x55;
    require(std::equal(payload.begin(),payload.end(),nds_firmware_bytes()+0x100),"live flash takes every guest byte");
    require(disk()==expected,"mixed page excludes only read-back mod bytes");
    spi(0x100,patch);
    require(disk()==expected,"later read-back preserves the last genuine guest change");
    reload();require(std::equal(expected.begin(),expected.end(),nds_firmware_bytes()),"mixed page reload");
}
void rollback() {
    require(apply(0x100,before(),patch,true)==0,"forced hook rolls back actual mod transaction");
    require(std::equal(seed.begin(),seed.end(),nds_firmware_bytes()),"rollback restores live bytes");
    require(nds_io_flush_firmware_save()&&disk()==seed,"rollback leaves saved flash unchanged");
    spi(0x100,patch);auto expected=seed;std::copy(patch.begin(),patch.end(),expected.begin()+0x100);
    require(disk()==expected,"rollback clears overlay ownership before a guest write");
}
void reset() {
    spi(0x110,{0x99});require(apply(0x100,before(),patch)==1,"activate before reset");
    nds_io_reset_firmware(seed.data(),uint32_t(seed.size()));
    require(nds_firmware_bytes()[0x110]==0x99,"reset retains genuine guest flash");
    require(apply(0x100,before(),patch)==1,"reset restores original bytes before guarded activation");
}
void replacement() {
    require(apply(0x100,before(),patch)==1,"activate before replacement");
    auto next=seed;next[0x101]=0x42;
    require(nds_io_replace_firmware(next.data(),uint32_t(next.size())),"replace flash");
    require(disk()==next,"explicit replacement persists");
    spi(0x100,patch);std::copy(patch.begin(),patch.end(),next.begin()+0x100);
    require(disk()==next,"replacement clears mod overlay ownership");
}
void no_mod_compatibility() {
    // Both revisions save this exact file; the driver compares their hashes.
    spi(0x100,{0xa1,0x55,0x25,0xd4});auto expected=seed;
    const std::vector<uint8_t> data{0xa1,0x55,0x25,0xd4};std::copy(data.begin(),data.end(),expected.begin()+0x100);
    require(disk()==expected,"unmodded SPI output is unchanged");
}
}
int main(int argc,char** argv) {
    if(argc!=2)return 2;root=argv[1];fs::create_directories(root);
    check_case("mod_flush",mod_flush);check_case("exit_reload_reactivate",exit_reload_reactivate);
    check_case("guest_spi",guest_spi);check_case("mixed_page",mixed_page);
    check_case("rollback",rollback);check_case("reset",reset);check_case("replacement",replacement);
    check_case("no_mod_compatibility",no_mod_compatibility);
    if(catalog)rmod_destroy(catalog);
    return failures?1:0;
}
