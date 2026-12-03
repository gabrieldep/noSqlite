#ifndef NOSQLITE_HEAP_H
#define NOSQLITE_HEAP_H

#include <stddef.h>
#include <stdint.h>

#include "../memory/buffer_pool/buffer_pool.h"
#include "page.h"

/*
 * Record store (file format v2): a linked chain of slotted pages holding
 * variable-size records. Both the catalog and every collection use one.
 *
 * Each slot starts with a 1-byte record header:
 *   0x00 inline:   header | payload                      (payload <= 4079 bytes)
 *   0x01 overflow: header | u32 total length | u32 first overflow page
 * Overflow pages (PAGE_TYPE_OVERFLOW) are chained through next_page_id. Each
 * one carries up to HEAP_OVERFLOW_CAPACITY payload bytes right after the page
 * header; PageHeader.free_space_end holds how many of them are used.
 *
 * Records keep their location (page + slot) until they are deleted or an
 * update no longer fits in the page, so indexes can point at locations.
 */

typedef struct RecordLocation {
    uint32_t page_id;
    uint16_t slot;
} RecordLocation;

#define HEAP_REC_INLINE 0x00
#define HEAP_REC_OVERFLOW 0x01
#define HEAP_OVERFLOW_STUB_SIZE 9
#define HEAP_OVERFLOW_CAPACITY (NOSQLITE_PAGE_SIZE - (int)sizeof(PageHeader))
#define HEAP_MAX_RECORD (16u * 1024u * 1024u + 16u * 1024u)

typedef struct Heap {
    BufferPool *pool;
    uint8_t page_type; /* PAGE_TYPE_DATA or PAGE_TYPE_CATALOG */
    uint16_t owner;    /* collection id stored in every page (0 for the catalog) */
    uint32_t first_page;
    uint32_t tail_page;
    uint32_t hint_page;  /* page most likely to have free space */
    uint64_t page_count; /* chain pages + overflow pages */
} Heap;

/* Called for every record. `data` is only valid during the call and the
 * visitor must not modify the heap. Return non-zero to stop. */
typedef int (*HeapVisitor)(RecordLocation loc, const uint8_t *data, size_t len, void *ctx);

/* Allocates the first page of a new, empty heap. */
int heap_create(BufferPool *pool, uint8_t page_type, uint16_t owner, Heap *out);

/* Opens an existing heap: walks the chain once (finding the tail and
 * counting pages) and calls `visitor` (may be NULL) for every record. */
int heap_attach(BufferPool *pool, uint8_t page_type, uint16_t owner, uint32_t first_page, HeapVisitor visitor,
                void *ctx, Heap *out);

int heap_insert(Heap *h, const uint8_t *data, size_t len, RecordLocation *out);

/* malloc'd copy of the record payload; the caller frees it. */
int heap_read(Heap *h, RecordLocation loc, uint8_t **out, size_t *out_len);

int heap_delete(Heap *h, RecordLocation loc);

/* Replaces a record. *loc is updated when the record had to move. */
int heap_update(Heap *h, RecordLocation *loc, const uint8_t *data, size_t len);

int heap_scan(Heap *h, HeapVisitor visitor, void *ctx);

/* Frees every page (chain and overflow) back to the free list. */
int heap_drop(Heap *h);

static inline uint64_t heap_storage_bytes(const Heap *h) {
    return h->page_count * (uint64_t)NOSQLITE_PAGE_SIZE;
}

#endif /* NOSQLITE_HEAP_H */
