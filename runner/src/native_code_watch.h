#pragma once
#include "physical_write.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <utility>
#include <vector>

// A generation names physical storage, so mirrors and cross-CPU aliases share
// one snapshot. Only words actually fetched by the translator are watched.
// Keep watches after eviction: a retranslation can safely reuse the snapshot.
class NdsNativeCodeWatch {
    struct Page {
        const uint32_t* generation;
        uint32_t value;
        const uint8_t* data;
        std::array<uint64_t,16> fetched{};
        std::array<uint32_t,1024> words{};
        std::vector<uint32_t> aliases;
        Page(const uint32_t* generation,const uint8_t* data):generation(generation),value(*generation),data(data){}
    };
    std::unordered_map<const uint32_t*,Page> pages;
    bool pending=false;
    template<class Invalidate> uint64_t scan(Page& p,unsigned first,unsigned end,Invalidate&& invalidate) {
        uint64_t changed=0;
        for(unsigned group=first/64;group<(end+63)/64;++group) {
            uint64_t bits=p.fetched[group];
            while(bits) {
                const unsigned i=group*64+std::countr_zero(bits);
                bits&=bits-1;
                if(i<first||i>=end)continue;
                ++checks;
                uint32_t value;std::memcpy(&value,p.data+i*4,4);
                if(value==p.words[i])continue;
                p.words[i]=value;++changed;
                for(uint32_t alias:p.aliases)invalidate(alias+i*4,4);
            }
        }
        return changed;
    }
public:
    uint64_t checks=0;
    void add(const uint32_t* generation,const uint8_t* data,uint32_t address,unsigned offset,uint32_t word) {
        auto [it,inserted]=pages.try_emplace(generation,generation,data);
        auto& p=it->second;
        const uint32_t base=address-offset;
        if(std::find(p.aliases.begin(),p.aliases.end(),base)==p.aliases.end())p.aliases.push_back(base);
        const unsigned i=offset/4;
        if(!(p.fetched[i/64]&(uint64_t{1}<<(i%64)))) {
            p.words[i]=word;p.fetched[i/64]|=uint64_t{1}<<(i%64);
        }
    }
    bool contains(const uint32_t* generation) const {return pages.contains(generation);}
    size_t size() const {return pages.size();}
    uint32_t address(const uint32_t* generation) const {
        auto at=pages.find(generation);
        return at==pages.end()||at->second.aliases.empty()?0:at->second.aliases.front();
    }
    bool intersects(const uint32_t* first,uint32_t count) const {
        if(count==1)return contains(first);
        for(const auto& [generation,p]:pages)
            if(nds_physical_write_may_touch(first,count,generation))return true;
        return false;
    }
    void clear() {pages.clear();pending=false;}
    void defer() {pending=true;}
    bool take_pending() {return std::exchange(pending,false);}
    template<class Invalidate> uint64_t validate(const uint32_t* first,uint32_t count,Invalidate&& invalidate) {
        uint64_t changed=0;
        const auto check=[&](Page& p) {
            if(p.value==*p.generation)return;
            changed+=scan(p,0,1024,invalidate);p.value=*p.generation;
        };
        if(first&&count==1) {
            auto at=pages.find(first);if(at!=pages.end())check(at->second);
        } else for(auto& [generation,p]:pages)
            if(!first||nds_physical_write_may_touch(first,count,generation))check(p);
        return changed;
    }
    template<class Invalidate> uint64_t written(const uint32_t* generation,unsigned offset,unsigned bytes,Invalidate&& invalidate) {
        auto at=pages.find(generation);if(at==pages.end())return 0;
        // The publisher skips this CPU only during this exact inline store.
        // Any earlier deferred publications must be validated before entering
        // native execution; they cannot be hidden by updating this generation.
        auto& p=at->second;
        const auto changed=scan(p,offset/4,(offset+bytes+3)/4,invalidate);
        // A pending deferred publication may have moved this generation too;
        // leave it stale so the deferred validation still scans the page.
        if(!pending)p.value=*generation;
        return changed;
    }
};
