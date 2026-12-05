#pragma once
#include <array>
#include <cstdint>

// Host diagnostics only; executable-byte validation is a separate mechanism.
struct NdsNativeWriteCensus {
    struct WriteCause {uint32_t writer,pc,page,changed;};
    std::array<WriteCause,256> write_causes{};
    uint64_t changed_code_words=0,unchanged_code_writes=0,write_cause_count=0;
    void record(uint64_t changed,uint32_t writer,uint32_t pc,uint32_t page) {
        changed_code_words+=changed;
        if(!changed)++unchanged_code_writes;
        write_causes[write_cause_count++%write_causes.size()]={writer,pc,page,uint32_t(changed)};
    }
};
