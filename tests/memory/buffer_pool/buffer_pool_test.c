#include <criterion/criterion.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "../../../src/core/memory/buffer_pool/buffer_pool.h"
#include "../../../src/core/storage/page_manager.h"
#include "../../../src/errors/storage_error.h"

static const char *TEST_DB = "test_buffer_pool.db";

static PageManager *setup_page_manager(void)
{
    remove(TEST_DB);
    PageManager *pm = page_manager_create(TEST_DB);
    cr_assert_not_null(pm);
    return pm;
}

static void teardown_page_manager(PageManager *pm)
{
    page_manager_destroy(pm);
    remove(TEST_DB);
}

static BufferPool *setup_buffer_pool(size_t pool_size, PageManager *pm)
{
    BufferPool *pool = buffer_pool_create(pool_size, pm);
    cr_assert_not_null(pool);
    return pool;
}

static void seed_page_on_disk(PageManager *pm, uint32_t page_id, const char *content)
{
    Page page;
    memset(&page, 0, sizeof(page));
    snprintf((char *)page.bytes, NOSQLITE_PAGE_SIZE, "%s", content);
    cr_assert_eq(page_manager_write(pm, page_id, &page), NOSQLITE_OK);
}

Test(buffer_pool, create_invalid_arguments)
{
    PageManager *pm = setup_page_manager();

    cr_assert_null(buffer_pool_create(0, pm));
    cr_assert_null(buffer_pool_create(4, NULL));

    teardown_page_manager(pm);
}

Test(buffer_pool, new_page_initializes_frame)
{
    PageManager *pm = setup_page_manager();
    BufferPool *pool = setup_buffer_pool(2, pm);

    int err = 0;
    uint32_t page_id = 7;
    Page *page = buffer_pool_new_page(pool, &page_id, &err);

    cr_assert_not_null(page);
    cr_assert_eq(err, NOSQLITE_OK);
    cr_assert_eq(page_id, 7);

    for (size_t i = 0; i < NOSQLITE_PAGE_SIZE; i++) {
        cr_assert_eq(page->bytes[i], 0);
    }

    cr_assert_eq(buffer_pool_unpin(pool, 7, 1), NOSQLITE_OK);
    buffer_pool_destroy(pool);
    teardown_page_manager(pm);
}

Test(buffer_pool, fetch_cache_hit_increments_pin)
{
    PageManager *pm = setup_page_manager();
    BufferPool *pool = setup_buffer_pool(2, pm);
    seed_page_on_disk(pm, 0, "cached page");

    int err = 0;
    Page *first = buffer_pool_fetch(pool, 0, &err);
    cr_assert_not_null(first);
    cr_assert_eq(err, NOSQLITE_OK);

    Page *second = buffer_pool_fetch(pool, 0, &err);
    cr_assert_not_null(second);
    cr_assert_eq(err, NOSQLITE_OK);
    cr_assert(first == second);

    cr_assert_eq(buffer_pool_unpin(pool, 0, 0), NOSQLITE_OK);
    cr_assert_eq(buffer_pool_unpin(pool, 0, 0), NOSQLITE_OK);

    buffer_pool_destroy(pool);
    teardown_page_manager(pm);
}

Test(buffer_pool, fetch_reads_page_from_disk)
{
    PageManager *pm = setup_page_manager();
    BufferPool *pool = setup_buffer_pool(2, pm);
    seed_page_on_disk(pm, 1, "disk page data");

    int err = 0;
    Page *page = buffer_pool_fetch(pool, 1, &err);

    cr_assert_not_null(page);
    cr_assert_eq(err, NOSQLITE_OK);
    cr_assert_str_eq((char *)page->bytes, "disk page data");

    cr_assert_eq(buffer_pool_unpin(pool, 1, 0), NOSQLITE_OK);

    buffer_pool_destroy(pool);
    teardown_page_manager(pm);
}

Test(buffer_pool, fetch_missing_page_on_disk)
{
    PageManager *pm = setup_page_manager();
    BufferPool *pool = setup_buffer_pool(2, pm);

    int err = 0;
    Page *page = buffer_pool_fetch(pool, 99, &err);

    cr_assert_null(page);
    cr_assert_eq(err, NOSQLITE_ERR_PAGE_NOT_FOUND);

    buffer_pool_destroy(pool);
    teardown_page_manager(pm);
}

Test(buffer_pool, unpin_marks_dirty)
{
    PageManager *pm = setup_page_manager();
    BufferPool *pool = setup_buffer_pool(2, pm);

    int err = 0;
    uint32_t page_id = 0;
    Page *page = buffer_pool_new_page(pool, &page_id, &err);
    cr_assert_not_null(page);

    snprintf((char *)page->bytes, NOSQLITE_PAGE_SIZE, "dirty data");
    cr_assert_eq(buffer_pool_unpin(pool, 0, 1), NOSQLITE_OK);
    cr_assert_eq(buffer_pool_flush_page(pool, 0), NOSQLITE_OK);

    page_manager_destroy(pm);
    pm = page_manager_create(TEST_DB);
    cr_assert_not_null(pm);

    Page disk_page;
    cr_assert_eq(page_manager_read(pm, 0, &disk_page), NOSQLITE_OK);
    cr_assert_str_eq((char *)disk_page.bytes, "dirty data");

    buffer_pool_destroy(pool);
    teardown_page_manager(pm);
}

Test(buffer_pool, unpin_errors)
{
    PageManager *pm = setup_page_manager();
    BufferPool *pool = setup_buffer_pool(2, pm);

    cr_assert_eq(buffer_pool_unpin(pool, 42, 0), NOSQLITE_ERR_PAGE_NOT_FOUND);
    cr_assert_eq(buffer_pool_unpin(NULL, 0, 0), NOSQLITE_ERR_PERMISSION_DENIED);

    int err = 0;
    uint32_t page_id = 0;
    Page *page = buffer_pool_new_page(pool, &page_id, &err);
    cr_assert_not_null(page);
    cr_assert_eq(buffer_pool_unpin(pool, 0, 0), NOSQLITE_OK);
    cr_assert_eq(buffer_pool_unpin(pool, 0, 0), NOSQLITE_ERR_PERMISSION_DENIED);

    buffer_pool_destroy(pool);
    teardown_page_manager(pm);
}

Test(buffer_pool, flush_page_not_found)
{
    PageManager *pm = setup_page_manager();
    BufferPool *pool = setup_buffer_pool(2, pm);

    cr_assert_eq(buffer_pool_flush_page(pool, 10), NOSQLITE_ERR_PAGE_NOT_FOUND);
    cr_assert_eq(buffer_pool_flush_page(NULL, 0), NOSQLITE_ERR_PERMISSION_DENIED);

    buffer_pool_destroy(pool);
    teardown_page_manager(pm);
}

Test(buffer_pool, flush_all_pages)
{
    PageManager *pm = setup_page_manager();
    BufferPool *pool = setup_buffer_pool(2, pm);

    int err = 0;
    uint32_t page_id = 0;
    Page *page0 = buffer_pool_new_page(pool, &page_id, &err);
    cr_assert_not_null(page0);
    snprintf((char *)page0->bytes, NOSQLITE_PAGE_SIZE, "page zero");

    page_id = 1;
    Page *page1 = buffer_pool_new_page(pool, &page_id, &err);
    cr_assert_not_null(page1);
    snprintf((char *)page1->bytes, NOSQLITE_PAGE_SIZE, "page one");

    cr_assert_eq(buffer_pool_flush_all_pages(pool), NOSQLITE_OK);

    page_manager_destroy(pm);
    pm = page_manager_create(TEST_DB);
    cr_assert_not_null(pm);

    Page disk_page;
    cr_assert_eq(page_manager_read(pm, 0, &disk_page), NOSQLITE_OK);
    cr_assert_str_eq((char *)disk_page.bytes, "page zero");

    cr_assert_eq(page_manager_read(pm, 1, &disk_page), NOSQLITE_OK);
    cr_assert_str_eq((char *)disk_page.bytes, "page one");

    buffer_pool_destroy(pool);
    teardown_page_manager(pm);
}

Test(buffer_pool, eviction_persists_dirty_page)
{
    PageManager *pm = setup_page_manager();
    BufferPool *pool = setup_buffer_pool(2, pm);

    int err = 0;
    uint32_t page_id = 0;
    Page *page0 = buffer_pool_new_page(pool, &page_id, &err);
    cr_assert_not_null(page0);
    snprintf((char *)page0->bytes, NOSQLITE_PAGE_SIZE, "evicted page");
    cr_assert_eq(buffer_pool_unpin(pool, 0, 1), NOSQLITE_OK);

    page_id = 1;
    Page *page1 = buffer_pool_new_page(pool, &page_id, &err);
    cr_assert_not_null(page1);
    cr_assert_eq(buffer_pool_unpin(pool, 1, 1), NOSQLITE_OK);

    page_id = 2;
    Page *page2 = buffer_pool_new_page(pool, &page_id, &err);
    cr_assert_not_null(page2);
    cr_assert_eq(buffer_pool_unpin(pool, 2, 1), NOSQLITE_OK);

    Page *reloaded = buffer_pool_fetch(pool, 0, &err);
    cr_assert_not_null(reloaded);
    cr_assert_eq(err, NOSQLITE_OK);
    cr_assert_str_eq((char *)reloaded->bytes, "evicted page");

    cr_assert_eq(buffer_pool_unpin(pool, 0, 0), NOSQLITE_OK);

    buffer_pool_destroy(pool);
    teardown_page_manager(pm);
}

Test(buffer_pool, pool_full_of_pinned_pages)
{
    PageManager *pm = setup_page_manager();
    BufferPool *pool = setup_buffer_pool(2, pm);

    int err = 0;
    uint32_t page_id = 0;
    cr_assert_not_null(buffer_pool_new_page(pool, &page_id, &err));

    page_id = 1;
    cr_assert_not_null(buffer_pool_new_page(pool, &page_id, &err));

    page_id = 2;
    Page *page = buffer_pool_new_page(pool, &page_id, &err);

    cr_assert_null(page);
    cr_assert_eq(err, NOSQLITE_ERR_PERMISSION_DENIED);

    buffer_pool_destroy(pool);
    teardown_page_manager(pm);
}

Test(buffer_pool, destroy_null_is_safe)
{
    buffer_pool_destroy(NULL);
}
