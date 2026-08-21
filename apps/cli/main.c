#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "core/memory/buffer_pool/buffer_pool.h"
#include "core/storage/page_manager.h"
#include "errors/storage_error.h"

int main(void) {
    const char *db_file = "test_engine.db";
    remove(db_file); // Ensure clean state

    // 1. Initialize Storage and Buffer Pool (Capacity: 2 Frames)
    PageManager *pm = page_manager_create(db_file);
    assert(pm != NULL);

    BufferPool *pool = buffer_pool_create(2, pm);
    assert(pool != NULL);

    int err = 0;
    uint32_t page_id;

    // 2. Create Page 0 in RAM, write custom data, and mark dirty
    page_id = 0;
    Page *p0 = buffer_pool_new_page(pool, &page_id, &err);
    assert(p0 != NULL);
    assert(err == NOSQLITE_OK);
    snprintf((char *)p0->bytes, NOSQLITE_PAGE_SIZE, "Data on Page 0");
    assert(buffer_pool_unpin(pool, 0, 1) == NOSQLITE_OK);

    // 3. Create Page 1 in RAM, write custom data, and mark dirty
    page_id = 1;
    Page *p1 = buffer_pool_new_page(pool, &page_id, &err);
    assert(p1 != NULL);
    assert(err == NOSQLITE_OK);
    snprintf((char *)p1->bytes, NOSQLITE_PAGE_SIZE, "Data on Page 1");
    assert(buffer_pool_unpin(pool, 1, 1) == NOSQLITE_OK);

    // 4. Trigger Eviction: Create Page 2 (Pool is full, P0 should be evicted to disk)
    page_id = 2;
    Page *p2 = buffer_pool_new_page(pool, &page_id, &err);
    assert(p2 != NULL);
    assert(err == NOSQLITE_OK);
    snprintf((char *)p2->bytes, NOSQLITE_PAGE_SIZE, "Data on Page 2");
    assert(buffer_pool_unpin(pool, 2, 1) == NOSQLITE_OK);

    // 5. Read Back Evicted Page: Fetch Page 0 from disk into RAM
    Page *p0_reloaded = buffer_pool_fetch(pool, 0, &err);
    assert(p0_reloaded != NULL);
    assert(err == NOSQLITE_OK);
    assert(strcmp((char *)p0_reloaded->bytes, "Data on Page 0") == 0);
    assert(buffer_pool_unpin(pool, 0, 0) == NOSQLITE_OK);

    // 6. Cleanup
    buffer_pool_destroy(pool);
    page_manager_destroy(pm);
    remove(db_file);

    printf("All Buffer Pool integration tests passed successfully!\n");

    return 0;
}
