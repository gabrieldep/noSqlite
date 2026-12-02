#include <criterion/criterion.h>
#include <stdio.h>
#include <string.h>

#include "core/memory/buffer_pool/buffer_pool.h"
#include "core/storage/page_manager.h"
#include "errors/storage_error.h"

/* Page manager + buffer pool end to end: eviction must write dirty pages to
 * disk and a later fetch must read them back. */
Test(engine_smoke, buffer_pool_eviction_round_trip)
{
    const char *db_file = "test_engine_smoke.db";
    remove(db_file);

    PageManager *pm = page_manager_create(db_file);
    cr_assert_not_null(pm);
    BufferPool *pool = buffer_pool_create(2, pm);
    cr_assert_not_null(pool);

    int err = 0;
    uint32_t page_id;

    page_id = 0;
    Page *p0 = buffer_pool_new_page(pool, &page_id, &err);
    cr_assert_not_null(p0);
    cr_assert_eq(err, NOSQLITE_OK);
    snprintf((char *)p0->bytes, NOSQLITE_PAGE_SIZE, "Data on Page 0");
    cr_assert_eq(buffer_pool_unpin(pool, 0, 1), NOSQLITE_OK);

    page_id = 1;
    Page *p1 = buffer_pool_new_page(pool, &page_id, &err);
    cr_assert_not_null(p1);
    snprintf((char *)p1->bytes, NOSQLITE_PAGE_SIZE, "Data on Page 1");
    cr_assert_eq(buffer_pool_unpin(pool, 1, 1), NOSQLITE_OK);

    /* Pool is full: page 0 gets evicted to disk. */
    page_id = 2;
    Page *p2 = buffer_pool_new_page(pool, &page_id, &err);
    cr_assert_not_null(p2);
    snprintf((char *)p2->bytes, NOSQLITE_PAGE_SIZE, "Data on Page 2");
    cr_assert_eq(buffer_pool_unpin(pool, 2, 1), NOSQLITE_OK);

    Page *p0_reloaded = buffer_pool_fetch(pool, 0, &err);
    cr_assert_not_null(p0_reloaded);
    cr_assert_eq(err, NOSQLITE_OK);
    cr_assert_str_eq((char *)p0_reloaded->bytes, "Data on Page 0");
    cr_assert_eq(buffer_pool_unpin(pool, 0, 0), NOSQLITE_OK);

    buffer_pool_destroy(pool);
    page_manager_destroy(pm);
    remove(db_file);
}
