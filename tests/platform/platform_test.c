#include <criterion/criterion.h>
#include <stdio.h>
#include <string.h>

#include "api/database.h"
#include "core/storage/page_manager.h"
#include "errors/storage_error.h"
#include "platform/platform.h"

static const char *TEST_FILE = "test_platform.db";

Test(platform, second_open_of_the_same_file_is_refused)
{
    remove(TEST_FILE);
    PlatFile *a = NULL, *b = NULL;
    cr_assert_eq(plat_file_open(TEST_FILE, &a), NOSQLITE_OK);
    cr_assert_eq(plat_file_open(TEST_FILE, &b), NOSQLITE_ERR_LOCKED);
    cr_assert_null(b);
    cr_assert_str_eq(nosqlite_strerror(NOSQLITE_ERR_LOCKED), "database file is locked by another process");
    plat_file_close(a);
    remove(TEST_FILE);
}

Test(platform, lock_is_released_on_close)
{
    remove(TEST_FILE);
    PlatFile *f = NULL;
    for (int i = 0; i < 3; i++) {
        cr_assert_eq(plat_file_open(TEST_FILE, &f), NOSQLITE_OK, "open #%d", i);
        plat_file_close(f);
    }
    remove(TEST_FILE);
}

Test(platform, page_manager_and_database_report_the_lock)
{
    remove(TEST_FILE);
    PageManager *pm = NULL, *other = NULL;
    cr_assert_eq(page_manager_open(TEST_FILE, &pm), NOSQLITE_OK);
    cr_assert_eq(page_manager_open(TEST_FILE, &other), NOSQLITE_ERR_LOCKED);
    page_manager_destroy(pm);
    remove(TEST_FILE);

    Database *db = NULL, *db2 = NULL;
    cr_assert_eq(db_open(TEST_FILE, &db), NOSQLITE_OK);
    cr_assert_eq(db_open(TEST_FILE, &db2), NOSQLITE_ERR_LOCKED);
    cr_assert_null(db2);
    db_close(db);
    cr_assert_eq(db_open(TEST_FILE, &db2), NOSQLITE_OK, "lock must be released by db_close");
    db_close(db2);
    remove(TEST_FILE);
}

Test(platform, opening_does_not_truncate_existing_data)
{
    remove(TEST_FILE);
    PlatFile *f = NULL;
    cr_assert_eq(plat_file_open(TEST_FILE, &f), NOSQLITE_OK);
    cr_assert_eq(plat_file_write_at(f, 0, "hello", 5), NOSQLITE_OK);
    plat_file_close(f);

    cr_assert_eq(plat_file_open(TEST_FILE, &f), NOSQLITE_OK);
    char buf[8] = {0};
    size_t n = 0;
    cr_assert_eq(plat_file_read_at(f, 0, buf, sizeof(buf), &n), NOSQLITE_OK);
    cr_assert_eq(n, 5);
    cr_assert_str_eq(buf, "hello");
    uint64_t size = 0;
    cr_assert_eq(plat_file_size(f, &size), NOSQLITE_OK);
    cr_assert_eq(size, 5);
    cr_assert_eq(plat_file_sync(f), NOSQLITE_OK);
    plat_file_close(f);
    remove(TEST_FILE);
}

Test(platform, page_offsets_are_64_bit)
{
    cr_assert_eq(sizeof(page_manager_offset(0)), 8);
    cr_assert_eq(page_manager_offset(1), 4096u);
    /* Page 524288 starts at 2 GiB: a 32-bit long would overflow here. */
    cr_assert_eq(page_manager_offset(524288u), 2147483648ULL);
    cr_assert_eq(page_manager_offset(UINT32_MAX), (uint64_t)UINT32_MAX * 4096u);
}

#ifndef _WIN32
/* Real I/O past 2 GiB. Uses /tmp because it is a sparse-file friendly
 * Linux file system (the repository may live on a Windows mount). */
Test(platform, read_and_write_beyond_2_gib)
{
    const char *path = "/tmp/nosqlite_test_large_offset.db";
    remove(path);
    PageManager *pm = NULL;
    cr_assert_eq(page_manager_open(path, &pm), NOSQLITE_OK);

    const uint32_t far_page = 600000u; /* ~2.3 GiB */
    Page out, in;
    memset(out.bytes, 0x5A, sizeof(out.bytes));
    out.bytes[0] = 0x01;
    out.bytes[NOSQLITE_PAGE_SIZE - 1] = 0x02;
    cr_assert_eq(page_manager_write(pm, far_page, &out), NOSQLITE_OK);
    cr_assert_eq(page_manager_read(pm, far_page, &in), NOSQLITE_OK);
    cr_assert_eq(memcmp(out.bytes, in.bytes, NOSQLITE_PAGE_SIZE), 0);
    cr_assert_eq(page_manager_read(pm, far_page + 1, &in), NOSQLITE_ERR_PAGE_NOT_FOUND);
    page_manager_destroy(pm);

    uint64_t size = 0;
    cr_assert_eq(plat_path_size(path, &size), NOSQLITE_OK);
    cr_assert_eq(size, page_manager_offset(far_page + 1));
    remove(path);
}
#endif

static int collect_names(const char *name, void *ctx)
{
    int *seen = ctx;
    if (strcmp(name, "a.txt") == 0) {
        seen[0]++;
    } else if (strcmp(name, "b.txt") == 0) {
        seen[1]++;
    } else {
        seen[2]++;
    }
    return 0;
}

Test(platform, directories)
{
    const char *dir = "test_platform_dir";
    remove("test_platform_dir/a.txt");
    remove("test_platform_dir/b.txt");
    cr_assert_eq(plat_mkdir(dir), NOSQLITE_OK);
    cr_assert_eq(plat_mkdir(dir), NOSQLITE_OK, "mkdir must accept an existing directory");
    cr_assert(plat_is_directory(dir));

    FILE *f = fopen("test_platform_dir/a.txt", "wb");
    fputs("x", f);
    fclose(f);
    f = fopen("test_platform_dir/b.txt", "wb");
    fclose(f);
    cr_assert_eq(plat_mkdir("test_platform_dir/sub"), NOSQLITE_OK);

    int seen[3] = {0, 0, 0};
    cr_assert_eq(plat_list_dir(dir, collect_names, seen), NOSQLITE_OK);
    cr_assert_eq(seen[0], 1);
    cr_assert_eq(seen[1], 1);
    cr_assert_eq(seen[2], 0, "subdirectories are not listed");

    cr_assert(plat_file_exists("test_platform_dir/a.txt"));
    cr_assert_eq(plat_remove_file("test_platform_dir/a.txt"), NOSQLITE_OK);
    cr_assert_not(plat_file_exists("test_platform_dir/a.txt"));
    cr_assert_eq(plat_remove_file("test_platform_dir/a.txt"), NOSQLITE_ERR_NOT_FOUND);
    remove("test_platform_dir/b.txt");
    remove("test_platform_dir/sub");
    remove(dir);
}

static PlatMutex *counter_mutex;
static int counter;

static void bump(void *arg)
{
    int times = *(int *)arg;
    for (int i = 0; i < times; i++) {
        plat_mutex_lock(counter_mutex);
        counter++;
        plat_mutex_unlock(counter_mutex);
    }
}

Test(platform, mutex_and_threads)
{
    counter_mutex = plat_mutex_create();
    cr_assert_not_null(counter_mutex);
    counter = 0;
    static int times = 10000;
    for (int i = 0; i < 4; i++) {
        cr_assert_eq(plat_thread_start(bump, &times), NOSQLITE_OK);
    }
    int64_t deadline = plat_monotonic_ms() + 10000;
    for (;;) {
        plat_mutex_lock(counter_mutex);
        int now = counter;
        plat_mutex_unlock(counter_mutex);
        if (now == 4 * times || plat_monotonic_ms() > deadline) {
            break;
        }
        plat_sleep_ms(5);
    }
    cr_assert_eq(counter, 4 * times);
    plat_mutex_destroy(counter_mutex);
}

Test(platform, time_and_random)
{
    int64_t now = plat_time_now_ms();
    cr_assert_gt(now, 1600000000000LL, "wall clock must be in milliseconds since 1970");
    uint8_t a[16], b[16];
    cr_assert_eq(plat_random_bytes(a, sizeof(a)), NOSQLITE_OK);
    cr_assert_eq(plat_random_bytes(b, sizeof(b)), NOSQLITE_OK);
    cr_assert_neq(memcmp(a, b, sizeof(a)), 0);
    cr_assert_gt(plat_getpid(), 0);
}
