/* function_consumer.h -- what an inline store of a generated guest function owes
 * the engine: FN_CONSUMER_HEADER of the core's function_abi.h. Plain C, because
 * every generated file includes it. guest_pages.h explains the tables.
 */
#ifndef NDS_FUNCTION_CONSUMER_H
#define NDS_FUNCTION_CONSUMER_H

#include <stdint.h>
#include <string.h>

#define NDS_GUEST_PAGES (1u << 20)

typedef struct NdsWritePage {
    uint8_t*  data;
    uint8_t*  written;      /* one flag per byte */
    uint32_t* generation;
} NdsWritePage;
/* For each page with a write entry. This table lies behind the page table. */
#define NDS_WRITE_PAGES(mem) ((const NdsWritePage* const*)(const void*)((mem) + NDS_GUEST_PAGES))

/* Raised by every write to guest RAM; coverage_manifest.h. */
#ifdef __cplusplus
extern "C++" uint64_t g_coverage_write_epoch;
#else
extern uint64_t g_coverage_write_epoch;
#endif

/* Equal to the bus for a page that nobody watches. */
#define FN_STORED(cx, mem, address, bytes, value) \
    do { \
        const NdsWritePage* const nds_page = NDS_WRITE_PAGES(mem)[(address) >> 12]; \
        memset(nds_page->written + ((address) & 4095u), 1, (bytes)); \
        if (++*nds_page->generation == 0u) *nds_page->generation = 1u; \
        ++g_coverage_write_epoch; \
    } while (0)

#endif
