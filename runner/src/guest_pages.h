// guest_pages.h -- physical 4 KB pages of guest memory, shared by every CPU
// and every CPU provider.
//
// A page is named by its generation cell (NdsBusFastWin::gen): mirrors and the
// views of both CPUs share it. The ROM images of the two BIOSes have cells too,
// so that code in them can be named the same way.
#pragma once

#include "coverage_manifest.h"
#include "function_consumer.h"
#include "function/function_abi.h"
#include "runtime_arm.h"

#include <cstdint>
#include <vector>

// ── Protected pages ─────────────────────────────────────────────────────
// Pages holding code that some provider has translated or bound. No page in the
// set has an inline write entry in any table of any CPU, so every store to it
// takes a path that ends in runtime_note_code_write_pages. Without that, an
// inline store of one CPU would leave stale code of the other one running.
//
// Adding a page removes its write entries at once, all aliases included. Pages
// leave the set only when the backing store itself is replaced (bus_init, a
// savestate load), which resets every provider.
void nds_protect_page(const uint32_t* cell);
bool nds_page_protected(const uint32_t* cell);

// The set in the form NdsNativeStorePages::refresh takes it.
struct NdsProtectedPages {
    bool contains(const uint32_t* cell) const { return nds_page_protected(cell); }
};

// ── Page tables ─────────────────────────────────────────────────────────
// One table per CPU, indexed by address >> 12, in the form that generated guest
// functions take it: host address less guest address, for reads and for writes. 0
// means the bus. An entry is always plain RAM of one physical page, so an access
// through it has no device effect and moves no deadline. What a store owes beside
// the data (FN_STORED in function_consumer.h) is in a second table behind it.
//
// Write entries also leave out protected pages and the virtual page at
// 0x027E0000, whose first bytes have a live-write observer. Selecting the
// offline ARM7 services excludes all write entries for their prewrite observer.
//
// The table stays at this address for the life of the process.
const FnPage* nds_page_table(NdsCpu cpu);
// bus_fast_refresh makes the tables of both CPUs stale. It cannot rebuild them:
// it may run before RAM exists and while the other CPU is active. Each is
// rebuilt at the next boundary of its own CPU, before guest code goes on.
bool nds_page_tables_stale(NdsCpu cpu);
void nds_page_tables_refresh(NdsCpu cpu);
// Distinct virtual pages with a live inline-store entry. A protected alias
// disappears from this count immediately, without waiting for a refresh.
uint32_t nds_inline_store_pages(NdsCpu cpu);

// ── Notices about code ──────────────────────────────────────────────────
// A provider that binds host functions to guest bytes marks the pages those
// bytes lie on. A write to a marked page, by any master of either CPU, is noted
// here and drops the deadline (g_nds_fast_limit), so that the provider looks at
// the bytes before the ARM9 or ARM7 instruction that follows. Nothing is marked
// and nothing noted while no such provider runs.
enum NdsCodePage : uint8_t {
    kNdsCodeBound = 1u,      // functions here are bound: compare them at once
    kNdsCodeDifferent = 2u,  // functions here were found changed: a write may
                             // have restored them; nothing has to stop for it
};
// Sets the marks of a page; any mark also protects it, for good.
void nds_mark_code_page(const uint32_t* cell, uint8_t marks);

struct NdsCodeNotices {
    struct Page {
        const uint32_t* cell;
        uint8_t marks;       // as they are now
    };
    std::vector<Page> written;   // each once, in the order of the first write
    bool remapped = false;       // TCM or shared WRAM moved
    bool replaced = false;       // the backing store was: all marks are gone
};
bool nds_code_notices_pending();
// True when something has to be compared before guest code goes on.
bool nds_code_notices_urgent();
NdsCodeNotices nds_take_code_notices();

// The two senders. A write without cells means "somewhere": the generation of
// every marked page is compared with the one last seen.
extern uint32_t g_nds_code_pages;   // number of marked pages
void nds_code_pages_written(const uint32_t* first, uint32_t count);
void nds_code_remapped();

// The backing store was replaced: forget everything known about its pages.
void nds_guest_pages_reset();
