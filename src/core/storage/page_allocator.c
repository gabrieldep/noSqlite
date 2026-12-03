#include "page_allocator.h"

#include <string.h>

#include "../../errors/storage_error.h"
#include "../util/bytes.h"

#define OFF_MAGIC 0
#define OFF_VERSION 8
#define OFF_PAGE_COUNT 12
#define OFF_FREE_HEAD 16
#define OFF_CATALOG 20

#define HEADER_PAGE_ID 0u

typedef struct FileHeader {
    uint32_t page_count;
    uint32_t free_list_head;
    uint32_t catalog_page;
} FileHeader;

static void header_encode(Page *page, const FileHeader *fh) {
    memset(page->bytes, 0, NOSQLITE_PAGE_SIZE);
    memcpy(page->bytes + OFF_MAGIC, NOSQLITE_MAGIC, 8);
    put_u32(page->bytes + OFF_VERSION, NOSQLITE_FORMAT_VERSION);
    put_u32(page->bytes + OFF_PAGE_COUNT, fh->page_count);
    put_u32(page->bytes + OFF_FREE_HEAD, fh->free_list_head);
    put_u32(page->bytes + OFF_CATALOG, fh->catalog_page);
}

static int header_decode(const Page *page, FileHeader *fh) {
    if (memcmp(page->bytes + OFF_MAGIC, NOSQLITE_MAGIC, 8) != 0) {
        return NOSQLITE_ERR_FILE_CORRUPTED;
    }
    if (get_u32(page->bytes + OFF_VERSION) != NOSQLITE_FORMAT_VERSION) {
        return NOSQLITE_ERR_UNSUPPORTED_VERSION;
    }
    fh->page_count = get_u32(page->bytes + OFF_PAGE_COUNT);
    fh->free_list_head = get_u32(page->bytes + OFF_FREE_HEAD);
    fh->catalog_page = get_u32(page->bytes + OFF_CATALOG);
    if (fh->page_count == 0 || fh->free_list_head >= fh->page_count ||
        fh->catalog_page >= fh->page_count) {
        return NOSQLITE_ERR_FILE_CORRUPTED;
    }
    return NOSQLITE_OK;
}

static int header_load(BufferPool *pool, FileHeader *fh) {
    int err = NOSQLITE_OK;
    Page *page = buffer_pool_fetch(pool, HEADER_PAGE_ID, &err);
    if (page == NULL) {
        return err != NOSQLITE_OK ? err : NOSQLITE_ERR_PAGE_NOT_FOUND;
    }
    int rc = header_decode(page, fh);
    buffer_pool_unpin(pool, HEADER_PAGE_ID, 0);
    return rc;
}

static int header_store(BufferPool *pool, const FileHeader *fh) {
    int err = NOSQLITE_OK;
    Page *page = buffer_pool_fetch(pool, HEADER_PAGE_ID, &err);
    if (page == NULL) {
        return err != NOSQLITE_OK ? err : NOSQLITE_ERR_PAGE_NOT_FOUND;
    }
    header_encode(page, fh);
    return buffer_pool_unpin(pool, HEADER_PAGE_ID, 1);
}

int page_allocator_init(BufferPool *pool) {
    if (pool == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }

    int err = NOSQLITE_OK;
    Page *page = buffer_pool_fetch(pool, HEADER_PAGE_ID, &err);
    if (page != NULL) {
        FileHeader fh;
        int rc = header_decode(page, &fh);
        buffer_pool_unpin(pool, HEADER_PAGE_ID, 0);
        return rc;
    }
    if (err != NOSQLITE_ERR_PAGE_NOT_FOUND) {
        return err;
    }

    /* Empty file: create page 0. */
    uint32_t id = HEADER_PAGE_ID;
    page = buffer_pool_new_page(pool, &id, &err);
    if (page == NULL) {
        return err;
    }
    FileHeader fh = {.page_count = 1, .free_list_head = 0, .catalog_page = 0};
    header_encode(page, &fh);
    int rc = buffer_pool_unpin(pool, HEADER_PAGE_ID, 1);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    return buffer_pool_flush_page(pool, HEADER_PAGE_ID);
}

Page *page_allocator_new_page(BufferPool *pool, uint32_t *out_page_id, int *err) {
    int dummy = NOSQLITE_OK;
    if (err == NULL) {
        err = &dummy;
    }
    if (pool == NULL || out_page_id == NULL) {
        *err = NOSQLITE_ERR_INVALID_ARGUMENT;
        return NULL;
    }

    FileHeader fh;
    int rc = header_load(pool, &fh);
    if (rc != NOSQLITE_OK) {
        *err = rc;
        return NULL;
    }

    Page *page = NULL;
    uint32_t id;

    if (fh.free_list_head != 0) {
        /* Reuse a freed page. */
        id = fh.free_list_head;
        page = buffer_pool_fetch(pool, id, err);
        if (page == NULL) {
            return NULL;
        }
        const PageHeader *ph = page_get_header_const(page);
        if (ph->page_type != PAGE_TYPE_FREE || ph->next_page_id >= fh.page_count) {
            buffer_pool_unpin(pool, id, 0);
            *err = NOSQLITE_ERR_FILE_CORRUPTED;
            return NULL;
        }
        fh.free_list_head = ph->next_page_id;
        memset(page->bytes, 0, NOSQLITE_PAGE_SIZE);
        /* Marked dirty at unpin time by the caller; make sure it is. */
        rc = header_store(pool, &fh);
        if (rc != NOSQLITE_OK) {
            buffer_pool_unpin(pool, id, 1);
            *err = rc;
            return NULL;
        }
    } else {
        id = fh.page_count;
        page = buffer_pool_new_page(pool, &id, err);
        if (page == NULL) {
            return NULL;
        }
        fh.page_count++;
        rc = header_store(pool, &fh);
        if (rc != NOSQLITE_OK) {
            buffer_pool_unpin(pool, id, 1);
            *err = rc;
            return NULL;
        }
    }

    *out_page_id = id;
    *err = NOSQLITE_OK;
    return page;
}

int page_allocator_free_page(BufferPool *pool, uint32_t page_id) {
    if (pool == NULL || page_id == HEADER_PAGE_ID) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }

    FileHeader fh;
    int rc = header_load(pool, &fh);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (page_id >= fh.page_count) {
        return NOSQLITE_ERR_PAGE_NOT_FOUND;
    }

    int err = NOSQLITE_OK;
    Page *page = buffer_pool_fetch(pool, page_id, &err);
    if (page == NULL) {
        return err;
    }
    if (page_get_header_const(page)->page_type == PAGE_TYPE_FREE) {
        buffer_pool_unpin(pool, page_id, 0);
        return NOSQLITE_ERR_INVALID_ARGUMENT; /* double free */
    }

    memset(page->bytes, 0, NOSQLITE_PAGE_SIZE);
    PageHeader *ph = page_get_header(page);
    ph->page_type = PAGE_TYPE_FREE;
    ph->next_page_id = fh.free_list_head;
    rc = buffer_pool_unpin(pool, page_id, 1);
    if (rc != NOSQLITE_OK) {
        return rc;
    }

    fh.free_list_head = page_id;
    return header_store(pool, &fh);
}

int page_allocator_page_count(BufferPool *pool, uint32_t *out_count) {
    FileHeader fh;
    if (pool == NULL || out_count == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    int rc = header_load(pool, &fh);
    if (rc == NOSQLITE_OK) {
        *out_count = fh.page_count;
    }
    return rc;
}

int page_allocator_get_catalog_page(BufferPool *pool, uint32_t *out_page_id) {
    FileHeader fh;
    if (pool == NULL || out_page_id == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    int rc = header_load(pool, &fh);
    if (rc == NOSQLITE_OK) {
        *out_page_id = fh.catalog_page;
    }
    return rc;
}

int page_allocator_set_catalog_page(BufferPool *pool, uint32_t page_id) {
    FileHeader fh;
    if (pool == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    int rc = header_load(pool, &fh);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (page_id >= fh.page_count) {
        return NOSQLITE_ERR_PAGE_NOT_FOUND;
    }
    fh.catalog_page = page_id;
    return header_store(pool, &fh);
}
