#ifndef NOSQLITE_PAGE_MANAGER_H
#define NOSQLITE_PAGE_MANAGER_H

#include <stdint.h>

#include "page.h"

/*
 * Layer 1: fixed-size page I/O on a single file.
 *
 * The file is opened with an exclusive lock (see platform/platform.h), so a
 * second open of the same file, from this or another process, fails with
 * NOSQLITE_ERR_LOCKED until the first one is closed.
 * Page offsets are 64-bit: page_id * NOSQLITE_PAGE_SIZE never overflows.
 */

typedef struct PageManager PageManager;

/* Opens (or creates) the file. Returns NOSQLITE_OK, NOSQLITE_ERR_LOCKED,
 * NOSQLITE_ERR_PERMISSION_DENIED or NOSQLITE_ERR_IO. */
int page_manager_open(const char *filepath, PageManager **out);

/* Same as page_manager_open, returning NULL on any failure. */
PageManager *page_manager_create(const char *filepath);

/* Releases the lock and closes the file. */
void page_manager_destroy(PageManager *pm);

int page_manager_read(PageManager *pm, uint32_t page_id, Page *out_page);
int page_manager_write(PageManager *pm, uint32_t page_id, const Page *in_page);

/* Forces everything written so far to stable storage (fsync). */
int page_manager_sync(PageManager *pm);

/* Byte offset of a page in the file. */
static inline uint64_t page_manager_offset(uint32_t page_id) {
    return (uint64_t)page_id * (uint64_t)NOSQLITE_PAGE_SIZE;
}

#endif /* NOSQLITE_PAGE_MANAGER_H */
