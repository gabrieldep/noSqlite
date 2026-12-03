#include <criterion/criterion.h>
#include <string.h>

#include "bson/bson.h"
#include "core/index/primary_index.h"
#include "errors/storage_error.h"

/* Canonical key of an int64 _id. */
static Buf key_of(int64_t n)
{
    Buf b;
    buf_init(&b);
    BsonValue v = bson_int64(n);
    cr_assert(bson_key_append(&b, &v));
    return b;
}

Test(primary_index, put_get_remove)
{
    PrimaryIndex *idx = primary_index_create();
    cr_assert_not_null(idx);
    Buf k = key_of(1);
    RecordLocation loc = {.page_id = 5, .slot = 3}, out;

    cr_assert_eq(primary_index_get(idx, k.data, k.len, &out), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(primary_index_put(idx, k.data, k.len, loc), NOSQLITE_OK);
    cr_assert_eq(primary_index_count(idx), 1);
    cr_assert_eq(primary_index_get(idx, k.data, k.len, &out), NOSQLITE_OK);
    cr_assert_eq(out.page_id, 5);
    cr_assert_eq(out.slot, 3);

    cr_assert_eq(primary_index_remove(idx, k.data, k.len), NOSQLITE_OK);
    cr_assert_eq(primary_index_remove(idx, k.data, k.len), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(primary_index_count(idx), 0);
    buf_free(&k);
    primary_index_destroy(idx);
}

Test(primary_index, numeric_ids_share_a_key)
{
    PrimaryIndex *idx = primary_index_create();
    Buf a, b;
    buf_init(&a);
    buf_init(&b);
    BsonValue one_int = bson_int32(1), one_double = bson_double(1.0), text = bson_string("1");
    bson_key_append(&a, &one_int);
    bson_key_append(&b, &one_double);
    primary_index_put(idx, a.data, a.len, (RecordLocation){7, 7});
    RecordLocation out;
    cr_assert_eq(primary_index_get(idx, b.data, b.len, &out), NOSQLITE_OK);
    cr_assert_eq(out.page_id, 7);
    buf_clear(&b);
    bson_key_append(&b, &text);
    cr_assert_eq(primary_index_get(idx, b.data, b.len, &out), NOSQLITE_ERR_NOT_FOUND);
    buf_free(&a);
    buf_free(&b);
    primary_index_destroy(idx);
}

Test(primary_index, put_overwrites_existing_key)
{
    PrimaryIndex *idx = primary_index_create();
    Buf k = key_of(9);
    RecordLocation a = {1, 1}, b = {2, 2}, out;
    primary_index_put(idx, k.data, k.len, a);
    primary_index_put(idx, k.data, k.len, b);
    cr_assert_eq(primary_index_count(idx), 1);
    primary_index_get(idx, k.data, k.len, &out);
    cr_assert_eq(out.page_id, 2);
    buf_free(&k);
    primary_index_destroy(idx);
}

Test(primary_index, grows_and_keeps_every_entry)
{
    PrimaryIndex *idx = primary_index_create();
    enum { N = 10000 };
    for (uint32_t i = 0; i < N; i++) {
        Buf k = key_of(i);
        RecordLocation loc = {.page_id = i, .slot = (uint16_t)(i % 100)};
        cr_assert_eq(primary_index_put(idx, k.data, k.len, loc), NOSQLITE_OK);
        buf_free(&k);
    }
    cr_assert_eq(primary_index_count(idx), N);
    for (uint32_t i = 0; i < N; i++) {
        Buf k = key_of(i);
        RecordLocation out;
        cr_assert_eq(primary_index_get(idx, k.data, k.len, &out), NOSQLITE_OK);
        cr_assert_eq(out.page_id, i);
        cr_assert_eq(out.slot, i % 100);
        buf_free(&k);
    }
    for (uint32_t i = 0; i < N; i += 2) {
        Buf k = key_of(i);
        cr_assert_eq(primary_index_remove(idx, k.data, k.len), NOSQLITE_OK);
        buf_free(&k);
    }
    cr_assert_eq(primary_index_count(idx), N / 2);
    Buf even = key_of(10), odd = key_of(11);
    cr_assert_eq(primary_index_get(idx, even.data, even.len, NULL), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(primary_index_get(idx, odd.data, odd.len, NULL), NOSQLITE_OK);
    buf_free(&even);
    buf_free(&odd);
    primary_index_destroy(idx);
}

Test(primary_index, clear_and_null_arguments)
{
    PrimaryIndex *idx = primary_index_create();
    for (uint32_t i = 0; i < 100; i++) {
        Buf k = key_of(i);
        primary_index_put(idx, k.data, k.len, (RecordLocation){i, 0});
        buf_free(&k);
    }
    primary_index_clear(idx);
    cr_assert_eq(primary_index_count(idx), 0);
    Buf k = key_of(3);
    cr_assert_eq(primary_index_get(idx, k.data, k.len, NULL), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(primary_index_put(NULL, k.data, k.len, (RecordLocation){0, 0}), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(primary_index_put(idx, NULL, 0, (RecordLocation){0, 0}), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(primary_index_count(NULL), 0);
    buf_free(&k);
    primary_index_destroy(NULL);
    primary_index_destroy(idx);
}
