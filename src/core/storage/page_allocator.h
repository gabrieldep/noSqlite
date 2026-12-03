#ifndef NOSQLITE_PAGE_ALLOCATOR_H
#define NOSQLITE_PAGE_ALLOCATOR_H

#include <stdint.h>

#include "../memory/buffer_pool/buffer_pool.h"
#include "page.h"

/*
 * File header stored in page 0 (little-endian):
 *   0..7   magic "NOSQLITE"
 *   8..11  format version
 *   12..15 page_count (total pages in the file, including page 0)
 *   16..19 free_list_head (0 = empty; page 0 is never free)
 *   20..23 catalog_page (0 = not created yet)
 *
 * Freed pages are chained through PageHeader.next_page_id.
 * The allocator needs a buffer pool with at least 3 frames.
 */

#define NOSQLITE_MAGIC "NOSQLITE"
/* Version 2: BSON documents, 1-byte record headers, overflow pages and a
 * catalog made of BSON records. Version 1 files are refused with
 * NOSQLITE_ERR_UNSUPPORTED_VERSION. */
#define NOSQLITE_FORMAT_VERSION 2u

/* Initializes page 0 on an empty file, or validates it on an existing one. */
int page_allocator_init(BufferPool *pool);

/* Returns a pinned, zeroed page (reusing a freed page when possible). The
 * caller must unpin it. */
Page *page_allocator_new_page(BufferPool *pool, uint32_t *out_page_id, int *err);

/* Returns a page to the free list. The page must not be pinned by the caller. */
int page_allocator_free_page(BufferPool *pool, uint32_t page_id);

int page_allocator_page_count(BufferPool *pool, uint32_t *out_count);
int page_allocator_get_catalog_page(BufferPool *pool, uint32_t *out_page_id);
int page_allocator_set_catalog_page(BufferPool *pool, uint32_t page_id);

#endif /* NOSQLITE_PAGE_ALLOCATOR_H */
