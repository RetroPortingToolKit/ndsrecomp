#include "mod_runtime.h"
#include "recomp_mod.h"
#include "state.h"
#include "io.h"
#include "toml.hpp"
#include <array>
#include <cstring>
#include <map>
#include <stdexcept>

namespace {
rmod_context* context = nullptr;
std::string game_id, original_sha256, activation_error;
std::array<uint8_t, 32> identity{};
std::map<std::string, NdsModHook> hooks;
struct Plugin { NdsModPlugin callback, reset; };
std::map<std::string, Plugin> plugins;
std::vector<NdsModHook> pending_hooks;
struct Operation { std::string space; uint64_t address; std::vector<uint8_t> expected, value; };
std::vector<Operation> operations;
std::vector<std::string> hook_ids;

std::vector<uint8_t> bytes(const std::string& s) {
    if (s.empty() || s.size()%2) throw std::runtime_error("Mod bytes must be nonempty hexadecimal pairs");
    std::vector<uint8_t> result;
    auto digit=[](char c) -> unsigned {
        if(c>='0'&&c<='9')return c-'0';
        if(c>='a'&&c<='f')return c-'a'+10;
        if(c>='A'&&c<='F')return c-'A'+10;
        throw std::runtime_error("Invalid mod byte");
    };
    for(size_t i=0;i<s.size();i+=2)result.push_back(uint8_t((digit(s[i])<<4)|digit(s[i+1])));
    return result;
}
int read(void*, const char* space, uint64_t address, uint8_t* dst, size_t size) {
    if (address>UINT32_MAX || size>UINT32_MAX) return 0;
    if (!std::strcmp(space,"cartridge")) return nds_io_mod_cartridge_read(uint32_t(address),dst,uint32_t(size));
    if (!std::strcmp(space,"firmware")) return nds_io_mod_firmware_read(uint32_t(address),dst,uint32_t(size));
    BusRegion region{};
    if(!bus_get_region(space,&region)||address>region.len||size>region.len-address)return 0;
    std::memcpy(dst,region.ptr+address,size);return 1;
}
int write(void*, const char* space, uint64_t address, const uint8_t* src, size_t size) {
    if(address>UINT32_MAX||size>UINT32_MAX)return 0;
    if(!std::strcmp(space,"cartridge"))return nds_io_mod_cartridge_write(uint32_t(address),src,uint32_t(size));
    if(!std::strcmp(space,"firmware"))return nds_io_mod_firmware_write(uint32_t(address),src,uint32_t(size));
    return bus_mod_write_region(space,uint32_t(address),src,uint32_t(size));
}
int hook(void*,const char* id) {
    auto it=hooks.find(id);
    if(it==hooks.end()||!it->second(true))return 0;
    pending_hooks.push_back(it->second);return 1;
}
void finish(void*,int committed) {
    if(!committed)for(auto it=pending_hooks.rbegin();it!=pending_hooks.rend();++it)(*it)(false);
    pending_hooks.clear();
}
void activate_memory_plan() {
    if(!activation_error.empty())return;
    try {
        char path[4096]{};
        if(!rmod_asset_get(context,"patches.toml",path,sizeof(path)))
            throw std::runtime_error("Memory-plan mod has no patches.toml asset");
        auto document=toml::parse_file(path);
        if(document["write"]&&!document["write"].is_array())
            throw std::runtime_error("Mod writes must be an array of tables");
        if(auto* array=document["write"].as_array())for(const auto& node:*array) {
            const auto* table=node.as_table();
            if(!table)throw std::runtime_error("Mod write must be a table");
            const auto& entry=*table;
            Operation o;
            o.space=entry["space"].value_or(std::string{});
            auto address=entry["address"].value<int64_t>();
            if(!address||*address<0)throw std::runtime_error("Invalid mod destination");
            o.address=uint64_t(*address);
            o.expected=bytes(entry["expected"].value_or(std::string{}));
            o.value=bytes(entry["value"].value_or(std::string{}));
            if(o.expected.size()!=o.value.size())throw std::runtime_error("Mod byte lengths differ");
            if(o.space=="ram9"||o.space=="ram7") {
                const char* physical=nullptr;uint32_t offset=0;
                if(o.address>UINT32_MAX||o.value.size()>UINT32_MAX||
                   !bus_mod_resolve_ram(o.space=="ram9"?9:7,uint32_t(o.address),uint32_t(o.value.size()),&physical,&offset))
                    throw std::runtime_error("Mod RAM destination is not mapped");
                o.space=physical;o.address=offset;
            }
            operations.push_back(std::move(o));
        }
        if(document["hook"]&&!document["hook"].is_array())
            throw std::runtime_error("Mod hooks must be an array of tables");
        if(auto* array=document["hook"].as_array())for(const auto& n:*array) {
            const auto* table=n.as_table();
            if(!table)throw std::runtime_error("Mod hook must be a table");
            auto id=(*table)["id"].value<std::string>();
            if(!id||!hooks.count(*id))throw std::runtime_error("Mod selects an unknown trusted hook");
            hook_ids.push_back(*id);
        }
    } catch(const std::exception& e) {activation_error=e.what();}
}
}
bool nds_mods_initialize(const std::filesystem::path& catalog,const std::filesystem::path& original,
                         const std::vector<uint8_t>& image,std::string& error,const char* input_id) {
    if(image.size()<0x200){error="Mod input image is truncated";return false;}
    if(input_id && *input_id) game_id=input_id;
    else game_id.assign(reinterpret_cast<const char*>(image.data()+0x0c),4);
    uint8_t hash[32]{};rmod_sha256_bytes(image.data(),image.size(),hash);
    constexpr char hex[]="0123456789abcdef";original_sha256.clear();
    for(uint8_t b:hash){original_sha256+=hex[b>>4];original_sha256+=hex[b&15];}
    if(context)rmod_destroy(context);
    context=rmod_create();
    if(!context){error="Cannot create mod catalog";return false;}
    if(!rmod_initialize(context,catalog.string().c_str(),game_id.c_str(),original_sha256.c_str())||
       !rmod_register_plugin(context,"nds.memory-plan","",activate_memory_plan)) {error=rmod_error(context);return false;}
    for(const auto& [id,plugin]:plugins)
        if(!rmod_register_plugin(context,id.c_str(),"",plugin.callback)) {error=rmod_error(context);return false;}
    if(!rmod_commit(context,original.string().c_str())) {error=rmod_error(context);return false;}
    rmod_identity(context,identity.data());return true;
}
bool nds_mods_activate(std::string& error) {
    if(!context)return true;
    activation_error.clear();operations.clear();hook_ids.clear();
    for(const auto& [id,plugin]:plugins)if(plugin.reset)plugin.reset();
    if(!rmod_activate(context)||!activation_error.empty()) {
        error=activation_error.empty()?rmod_error(context):activation_error;return false;
    }
    std::vector<rmod_patch> patches;
    for(const auto& o:operations)patches.push_back({o.space.c_str(),o.address,o.expected.data(),o.value.data(),o.value.size()});
    std::vector<rmod_hook> selected;
    for(const auto& id:hook_ids)selected.push_back({id.c_str()});
    rmod_engine engine{};
    engine.game_id=game_id.c_str();engine.original_image_sha256=original_sha256.c_str();
    engine.begin=[](void*){pending_hooks.clear();return 1;};
    engine.read=read;engine.write=write;engine.hook=hook;engine.finish=finish;
    if(rmod_apply(context,patches.data(),patches.size(),selected.data(),selected.size(),&engine,identity.data())!=1) {
        error=rmod_error(context);return false;
    }
    return true;
}
const uint8_t* nds_mods_identity(){return identity.data();}
bool nds_mods_register_hook(const char* id,NdsModHook callback) {
    return id&&*id&&callback&&hooks.emplace(id,callback).second;
}
bool nds_mods_register_plugin(const char* id,NdsModPlugin callback,NdsModPlugin reset) {
    return id&&*id&&callback&&plugins.emplace(id,Plugin{callback,reset}).second;
}
bool nds_mods_plugin_asset(const char* relative,char* out,unsigned capacity) {
    return context&&relative&&out&&capacity&&rmod_asset_get(context,relative,out,capacity)==1;
}
const char* nds_mods_game_id(){return game_id.c_str();}
