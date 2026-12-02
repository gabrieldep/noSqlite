#include <criterion/criterion.h>
#include <stdio.h>
#include <string.h>

#include "core/memory/buffer_pool/buffer_pool.h"
#include "core/storage/page_allocator.h"
#include "core/storage/page_manager.h"
#include "errors/storage_error.h"

static const char *TEST_DB = "test_page_allocator.db";

typedef struct Env {
    PageManager *pm;
    BufferPool *pool;
} Env;

static void env_open(Env *env, size_t frames)
{
    env->pm = page_manager_create(TEST_DB);
    cr_assert_not_null(env->pm);
    env->pool = buffer_pool_create(frames, env->pm);
    cr_assert_not_null(env->pool);
}

static void env_close(Env *env)
{
    buffer_pool_destroy(env->pool);
    page_manager_destroy(env->pm);
}

static uint32_t alloc_page(Env *env, char marker)
{
    uint32_t id = 0;
    int err = -1;
    Page *p = page_allocator_new_page(env->pool, &id, &err);
    cr_assert_not_null(p);
    cr_assert_eq(err, NOSQLITE_OK);
    for (size_t i = 0; i < NOSQLITE_PAGE_SIZE; i++) {
        cr_assert_eq(p->bytes[i], 0, "new page must be zeroed");
    }
    p->bytes[100] = (uint8_t)marker;
    p->bytes[0] = PAGE_TYPE_DATA; /* anything but FREE */
    cr_assert_eq(buffer_pool_unpin(env->pool, id, 1), NOSQLITE_OK);
    return id;
}

Test(page_allocator, init_creates_header_on_empty_file)
{
    remove(TEST_DB);
    Env env;
    env_open(&env, 4);
    cr_assert_eq(page_allocator_init(env.pool), NOSQLITE_OK);
    uint32_t count = 0;
    cr_assert_eq(page_allocator_page_count(env.pool, &count), NOSQLITE_OK);
    cr_assert_eq(count, 1);
    env_close(&env);
    remove(TEST_DB);
}

Test(page_allocator, allocates_sequential_ids)
{
    remove(TEST_DB);
    Env env;
    env_open(&env, 4);
    cr_assert_eq(page_allocator_init(env.pool), NOSQLITE_OK);
    cr_assert_eq(alloc_page(&env, 'a'), 1);
    cr_assert_eq(alloc_page(&env, 'b'), 2);
    cr_assert_eq(alloc_page(&env, 'c'), 3);
    uint32_t count;
    page_allocator_page_count(env.pool, &count);
    cr_assert_eq(count, 4);
    env_close(&env);
    remove(TEST_DB);
}

Test(page_allocator, freed_pages_are_reused_lifo_and_zeroed)
{
    remove(TEST_DB);
    Env env;
    env_open(&env, 4);
    cr_assert_eq(page_allocator_init(env.pool), NOSQLITE_OK);
    uint32_t p1 = alloc_page(&env, 'a');
    uint32_t p2 = alloc_page(&env, 'b');
    uint32_t p3 = alloc_page(&env, 'c');

    cr_assert_eq(page_allocator_free_page(env.pool, p1), NOSQLITE_OK);
    cr_assert_eq(page_allocator_free_page(env.pool, p3), NOSQLITE_OK);

    cr_assert_eq(alloc_page(&env, 'x'), p3);
    cr_assert_eq(alloc_page(&env, 'y'), p1);
    uint32_t fresh = alloc_page(&env, 'z');
    cr_assert_eq(fresh, p3 + 1);
    (void)p2;

    uint32_t count;
    page_allocator_page_count(env.pool, &count);
    cr_assert_eq(count, 5);
    env_close(&env);
    remove(TEST_DB);
}

Test(page_allocator, double_free_and_bad_ids_are_rejected)
{
    remove(TEST_DB);
    Env env;
    env_open(&env, 4);
    cr_assert_eq(page_allocator_init(env.pool), NOSQLITE_OK);
    uint32_t p1 = alloc_page(&env, 'a');
    cr_assert_eq(page_allocator_free_page(env.pool, p1), NOSQLITE_OK);
    cr_assert_eq(page_allocator_free_page(env.pool, p1), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(page_allocator_free_page(env.pool, 0), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(page_allocator_free_page(env.pool, 99), NOSQLITE_ERR_PAGE_NOT_FOUND);
    env_close(&env);
    remove(TEST_DB);
}

Test(page_allocator, state_persists_across_reopen)
{
    remove(TEST_DB);
    Env env;
    env_open(&env, 4);
    cr_assert_eq(page_allocator_init(env.pool), NOSQLITE_OK);
    uint32_t p1 = alloc_page(&env, 'a');
    uint32_t p2 = alloc_page(&env, 'b');
    alloc_page(&env, 'c');
    cr_assert_eq(page_allocator_free_page(env.pool, p2), NOSQLITE_OK);
    cr_assert_eq(page_allocator_set_catalog_page(env.pool, p1), NOSQLITE_OK);
    env_close(&env);

    env_open(&env, 4);
    cr_assert_eq(page_allocator_init(env.pool), NOSQLITE_OK);
    uint32_t count, catalog;
    page_allocator_page_count(env.pool, &count);
    page_allocator_get_catalog_page(env.pool, &catalog);
    cr_assert_eq(count, 4);
    cr_assert_eq(catalog, p1);
    cr_assert_eq(alloc_page(&env, 'n'), p2, "free list must survive reopen");
    env_close(&env);
    remove(TEST_DB);
}

Test(page_allocator, works_with_tiny_pool_via_eviction)
{
    remove(TEST_DB);
    Env env;
    env_open(&env, 3);
    cr_assert_eq(page_allocator_init(env.pool), NOSQLITE_OK);
    uint32_t ids[20];
    for (int i = 0; i < 20; i++) {
        ids[i] = alloc_page(&env, (char)('a' + i));
    }
    for (int i = 0; i < 20; i++) {
        int err;
        Page *p = buffer_pool_fetch(env.pool, ids[i], &err);
        cr_assert_not_null(p);
        cr_assert_eq(p->bytes[100], (uint8_t)('a' + i));
        buffer_pool_unpin(env.pool, ids[i], 0);
    }
    env_close(&env);
    remove(TEST_DB);
}

Test(page_allocator, rejects_file_with_bad_magic)
{
    remove(TEST_DB);
    PageManager *pm = page_manager_create(TEST_DB);
    Page junk;
    memset(&junk, 0x7F, sizeof(junk));
    cr_assert_eq(page_manager_write(pm, 0, &junk), NOSQLITE_OK);
    page_manager_destroy(pm);

    Env env;
    env_open(&env, 4);
    cr_assert_eq(page_allocator_init(env.pool), NOSQLITE_ERR_FILE_CORRUPTED);
    env_close(&env);
    remove(TEST_DB);
}

Test(page_allocator, invalid_arguments)
{
    int err = 0;
    uint32_t id;
    cr_assert_eq(page_allocator_init(NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_null(page_allocator_new_page(NULL, &id, &err));
    cr_assert_eq(err, NOSQLITE_ERR_INVALID_ARGUMENT);
}
