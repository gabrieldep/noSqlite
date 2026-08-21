#include <criterion/criterion.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "../../../src/core/storage/page_manager.h"
#include "../../../src/errors/storage_error.h"

static const char *TEST_DB = "test_page_manager.db";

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

static void write_test_pattern(Page *page, char marker)
{
    memset(page->bytes, marker, NOSQLITE_PAGE_SIZE);
}

Test(page_manager, create_and_destroy)
{
    PageManager *pm = setup_page_manager();
    teardown_page_manager(pm);
}

Test(page_manager, write_and_read_page)
{
    PageManager *pm = setup_page_manager();

    Page written;
    Page read_back;
    write_test_pattern(&written, 'A');

    cr_assert_eq(page_manager_write(pm, 0, &written), NOSQLITE_OK);
    cr_assert_eq(page_manager_read(pm, 0, &read_back), NOSQLITE_OK);
    cr_assert_eq(memcmp(written.bytes, read_back.bytes, NOSQLITE_PAGE_SIZE), 0);

    teardown_page_manager(pm);
}

Test(page_manager, read_missing_page)
{
    PageManager *pm = setup_page_manager();

    Page page;
    int err = page_manager_read(pm, 3, &page);

    cr_assert_eq(err, NOSQLITE_ERR_PAGE_NOT_FOUND);

    teardown_page_manager(pm);
}

Test(page_manager, read_null_arguments)
{
    Page page;

    cr_assert_eq(page_manager_read(NULL, 0, &page), NOSQLITE_ERR_DISK_READ_FAILURE);
}

Test(page_manager, write_null_arguments)
{
    cr_assert_eq(page_manager_write(NULL, 0, NULL), NOSQLITE_ERR_DISK_WRITE_FAILURE);
}

Test(page_manager, write_multiple_pages_at_correct_offsets)
{
    PageManager *pm = setup_page_manager();

    Page page0;
    Page page1;
    Page read_back;

    write_test_pattern(&page0, 'X');
    write_test_pattern(&page1, 'Y');

    cr_assert_eq(page_manager_write(pm, 0, &page0), NOSQLITE_OK);
    cr_assert_eq(page_manager_write(pm, 1, &page1), NOSQLITE_OK);

    cr_assert_eq(page_manager_read(pm, 0, &read_back), NOSQLITE_OK);
    cr_assert_eq(read_back.bytes[0], 'X');

    cr_assert_eq(page_manager_read(pm, 1, &read_back), NOSQLITE_OK);
    cr_assert_eq(read_back.bytes[0], 'Y');

    teardown_page_manager(pm);
}

Test(page_manager, reopen_existing_file)
{
    Page written;
    write_test_pattern(&written, 'Z');

    remove(TEST_DB);
    PageManager *pm = page_manager_create(TEST_DB);
    cr_assert_not_null(pm);
    cr_assert_eq(page_manager_write(pm, 0, &written), NOSQLITE_OK);
    page_manager_destroy(pm);

    pm = page_manager_create(TEST_DB);
    cr_assert_not_null(pm);

    Page read_back;
    cr_assert_eq(page_manager_read(pm, 0, &read_back), NOSQLITE_OK);
    cr_assert_eq(read_back.bytes[0], 'Z');

    teardown_page_manager(pm);
}
