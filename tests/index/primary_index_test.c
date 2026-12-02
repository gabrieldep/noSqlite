#include <criterion/criterion.h>
#include <string.h>

#include "core/index/primary_index.h"
#include "errors/storage_error.h"

static Uuid make_id(uint32_t n)
{
    Uuid u;
    memset(&u, 0, sizeof(u));
    u.bytes[0] = (uint8_t)(n);
    u.bytes[1] = (uint8_t)(n >> 8);
    u.bytes[2] = (uint8_t)(n >> 16);
    u.bytes[15] = 0xAB;
    return u;
}

Test(primary_index, put_get_remove)
{
    PrimaryIndex *idx = primary_index_create();
    cr_assert_not_null(idx);
    Uuid id = make_id(1);
    RecordLocation loc = {.page_id = 5, .slot = 3}, out;

    cr_assert_eq(primary_index_get(idx, &id, &out), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(primary_index_put(idx, &id, loc), NOSQLITE_OK);
    cr_assert_eq(primary_index_count(idx), 1);
    cr_assert_eq(primary_index_get(idx, &id, &out), NOSQLITE_OK);
    cr_assert_eq(out.page_id, 5);
    cr_assert_eq(out.slot, 3);

    cr_assert_eq(primary_index_remove(idx, &id), NOSQLITE_OK);
    cr_assert_eq(primary_index_remove(idx, &id), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(primary_index_count(idx), 0);
    primary_index_destroy(idx);
}

Test(primary_index, put_overwrites_existing_key)
{
    PrimaryIndex *idx = primary_index_create();
    Uuid id = make_id(9);
    RecordLocation a = {1, 1}, b = {2, 2}, out;
    primary_index_put(idx, &id, a);
    primary_index_put(idx, &id, b);
    cr_assert_eq(primary_index_count(idx), 1);
    primary_index_get(idx, &id, &out);
    cr_assert_eq(out.page_id, 2);
    primary_index_destroy(idx);
}

Test(primary_index, grows_and_keeps_every_entry)
{
    PrimaryIndex *idx = primary_index_create();
    enum { N = 10000 };
    for (uint32_t i = 0; i < N; i++) {
        Uuid id = make_id(i);
        RecordLocation loc = {.page_id = i, .slot = (uint16_t)(i % 100)};
        cr_assert_eq(primary_index_put(idx, &id, loc), NOSQLITE_OK);
    }
    cr_assert_eq(primary_index_count(idx), N);
    for (uint32_t i = 0; i < N; i++) {
        Uuid id = make_id(i);
        RecordLocation out;
        cr_assert_eq(primary_index_get(idx, &id, &out), NOSQLITE_OK);
        cr_assert_eq(out.page_id, i);
        cr_assert_eq(out.slot, i % 100);
    }
    for (uint32_t i = 0; i < N; i += 2) {
        Uuid id = make_id(i);
        cr_assert_eq(primary_index_remove(idx, &id), NOSQLITE_OK);
    }
    cr_assert_eq(primary_index_count(idx), N / 2);
    Uuid even = make_id(10), odd = make_id(11);
    cr_assert_eq(primary_index_get(idx, &even, NULL), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(primary_index_get(idx, &odd, NULL), NOSQLITE_OK);
    primary_index_destroy(idx);
}

Test(primary_index, clear_empties_the_index)
{
    PrimaryIndex *idx = primary_index_create();
    for (uint32_t i = 0; i < 100; i++) {
        Uuid id = make_id(i);
        RecordLocation loc = {i, 0};
        primary_index_put(idx, &id, loc);
    }
    primary_index_clear(idx);
    cr_assert_eq(primary_index_count(idx), 0);
    Uuid id = make_id(3);
    cr_assert_eq(primary_index_get(idx, &id, NULL), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(primary_index_put(idx, &id, (RecordLocation){1, 1}), NOSQLITE_OK);
    primary_index_destroy(idx);
}

Test(primary_index, null_arguments)
{
    PrimaryIndex *idx = primary_index_create();
    Uuid id = make_id(1);
    RecordLocation loc = {0, 0};
    cr_assert_eq(primary_index_put(NULL, &id, loc), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(primary_index_put(idx, NULL, loc), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(primary_index_count(NULL), 0);
    primary_index_destroy(NULL);
    primary_index_destroy(idx);
}
