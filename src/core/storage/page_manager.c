#include "page_manager.h"

#include <stdlib.h>
#include <string.h>

#include "../../errors/storage_error.h"
#include "../../platform/platform.h"

struct PageManager {
    PlatFile *file;
};

int page_manager_open(const char *filepath, PageManager **out) {
    if (filepath == NULL || out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    PageManager *pm = calloc(1, sizeof(PageManager));
    if (pm == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    int rc = plat_file_open(filepath, &pm->file);
    if (rc != NOSQLITE_OK) {
        free(pm);
        return rc;
    }
    *out = pm;
    return NOSQLITE_OK;
}

PageManager *page_manager_create(const char *filepath) {
    PageManager *pm = NULL;
    return page_manager_open(filepath, &pm) == NOSQLITE_OK ? pm : NULL;
}

void page_manager_destroy(PageManager *pm) {
    if (pm != NULL) {
        plat_file_close(pm->file);
        free(pm);
    }
}

int page_manager_read(PageManager *pm, uint32_t page_id, Page *out_page) {
    if (pm == NULL || pm->file == NULL || out_page == NULL) {
        return NOSQLITE_ERR_DISK_READ_FAILURE;
    }
    size_t n = 0;
    int rc = plat_file_read_at(pm->file, page_manager_offset(page_id), out_page->bytes,
                               NOSQLITE_PAGE_SIZE, &n);
    if (rc != NOSQLITE_OK) {
        return NOSQLITE_ERR_DISK_READ_FAILURE;
    }
    if (n < NOSQLITE_PAGE_SIZE) {
        memset(out_page->bytes + n, 0, NOSQLITE_PAGE_SIZE - n);
        return NOSQLITE_ERR_PAGE_NOT_FOUND;
    }
    return NOSQLITE_OK;
}

int page_manager_write(PageManager *pm, uint32_t page_id, const Page *in_page) {
    if (pm == NULL || pm->file == NULL || in_page == NULL) {
        return NOSQLITE_ERR_DISK_WRITE_FAILURE;
    }
    int rc = plat_file_write_at(pm->file, page_manager_offset(page_id), in_page->bytes,
                                NOSQLITE_PAGE_SIZE);
    return rc == NOSQLITE_OK ? NOSQLITE_OK : NOSQLITE_ERR_DISK_WRITE_FAILURE;
}

int page_manager_sync(PageManager *pm) {
    if (pm == NULL || pm->file == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    return plat_file_sync(pm->file);
}
