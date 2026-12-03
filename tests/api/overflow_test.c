#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api/database.h"
#include "platform/platform.h"

static const char *TEST_DB = "test_overflow.nosqlite";

/* {_id: id, data: BinData(n)} with a recognizable byte pattern. */
static BsonDoc big_doc(int id, size_t n, uint8_t seed)
{
    uint8_t *payload = malloc(n ? n : 1);
    for (size_t i = 0; i < n; i++) {
        payload[i] = (uint8_t)(seed + i * 31 + (i >> 12));
    }
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_int32(&b, "_id", id);
    bson_append_binary(&b, "data", BSON_SUBTYPE_GENERIC, payload, n);
    BsonDoc d = {0};
    cr_assert_eq(bson_builder_finish(&b, &d), NOSQLITE_OK);
    bson_builder_free(&b);
    free(payload);
    return d;
}

static void expect_same(Collection *c, int id, const BsonDoc *expected)
{
    BsonValue key = bson_int32(id);
    BsonDoc found = {0};
    cr_assert_eq(collection_find_by_id(c, &key, &found), NOSQLITE_OK, "id %d", id);
    cr_assert_eq(found.len, expected->len, "id %d: size %zu != %zu", id, found.len, expected->len);
    cr_assert_eq(memcmp(found.data, expected->data, found.len), 0, "id %d: content differs", id);
    bson_doc_free(&found);
}

static uint64_t file_size(void)
{
    uint64_t size = 0;
    plat_path_size(TEST_DB, &size);
    return size;
}

static Database *open_db(void)
{
    Database *db = NULL;
    cr_assert_eq(db_open(TEST_DB, &db), NOSQLITE_OK);
    return db;
}

Test(overflow, documents_of_5kb_1mb_and_16mb_round_trip_and_persist)
{
    remove(TEST_DB);
    Database *db = open_db();
    Collection *c = NULL;
    cr_assert_eq(db_create_collection(db, "big", &c, NULL), NOSQLITE_OK);

    /* 25 bytes of BSON overhead: the last one is exactly 16 MiB. */
    BsonDoc docs[3] = {big_doc(1, 5 * 1024, 1), big_doc(2, 1024 * 1024, 2), big_doc(3, BSON_MAX_DOC_SIZE - 25, 3)};
    cr_assert_eq(docs[2].len, (size_t)BSON_MAX_DOC_SIZE);
    for (int i = 0; i < 3; i++) {
        NsError err;
        cr_assert_eq(collection_insert(c, docs[i].data, docs[i].len, NULL, &err), NOSQLITE_OK, "%s", err.msg);
    }
    /* A small document still lives inline next to the big ones. */
    BsonDoc small = big_doc(4, 10, 4);
    cr_assert_eq(collection_insert(c, small.data, small.len, NULL, NULL), NOSQLITE_OK);

    for (int i = 0; i < 3; i++) {
        expect_same(c, i + 1, &docs[i]);
    }
    cr_assert_gt(collection_storage_size(c), (uint64_t)BSON_MAX_DOC_SIZE + 1024 * 1024);

    db_close(db);
    db = open_db();
    c = db_get_collection(db, "big");
    cr_assert_eq(collection_count(c), 4);
    for (int i = 0; i < 3; i++) {
        expect_same(c, i + 1, &docs[i]);
    }
    expect_same(c, 4, &small);
    cr_assert_gt(collection_data_size(c), (uint64_t)BSON_MAX_DOC_SIZE);
    db_close(db);
    for (int i = 0; i < 3; i++) {
        bson_doc_free(&docs[i]);
    }
    bson_doc_free(&small);
    remove(TEST_DB);
}

Test(overflow, documents_above_16mb_are_rejected)
{
    remove(TEST_DB);
    Database *db = open_db();
    Collection *c = NULL;
    db_create_collection(db, "big", &c, NULL);
    BsonDoc d = big_doc(1, BSON_MAX_DOC_SIZE - 24, 0);
    NsError err;
    cr_assert_eq(collection_insert(c, d.data, d.len, NULL, &err), NOSQLITE_ERR_DOC_TOO_LARGE);
    cr_assert_eq(err.code, MONGO_BSON_OBJECT_TOO_LARGE);
    cr_assert_not_null(strstr(err.msg, "too large"));
    cr_assert_eq(collection_count(c), 0);
    bson_doc_free(&d);
    db_close(db);
    remove(TEST_DB);
}

Test(overflow, deleting_returns_pages_and_reinsertion_reuses_them)
{
    remove(TEST_DB);
    Database *db = open_db();
    Collection *c = NULL;
    db_create_collection(db, "big", &c, NULL);
    BsonDoc docs[4];
    for (int i = 0; i < 4; i++) {
        docs[i] = big_doc(i, 300 * 1024, (uint8_t)i);
        cr_assert_eq(collection_insert(c, docs[i].data, docs[i].len, NULL, NULL), NOSQLITE_OK);
    }
    uint64_t storage_full = collection_storage_size(c);
    db_close(db);
    uint64_t size_full = file_size();

    db = open_db();
    c = db_get_collection(db, "big");
    cr_assert_eq(collection_storage_size(c), storage_full, "page accounting survives a reopen");
    for (int i = 0; i < 4; i++) {
        BsonValue id = bson_int32(i);
        cr_assert_eq(collection_delete_by_id(c, &id), NOSQLITE_OK);
    }
    cr_assert_lt(collection_storage_size(c), 2 * 4096, "only the first data page is left");
    for (int i = 0; i < 4; i++) {
        cr_assert_eq(collection_insert(c, docs[i].data, docs[i].len, NULL, NULL), NOSQLITE_OK);
    }
    db_close(db);
    cr_assert_eq(file_size(), size_full, "overflow pages must be reused from the free list");

    db = open_db();
    c = db_get_collection(db, "big");
    for (int i = 0; i < 4; i++) {
        expect_same(c, i, &docs[i]);
        bson_doc_free(&docs[i]);
    }
    db_close(db);
    remove(TEST_DB);
}

Test(overflow, updates_move_between_inline_and_overflow)
{
    remove(TEST_DB);
    Database *db = open_db();
    Collection *c = NULL;
    db_create_collection(db, "u", &c, NULL);
    BsonDoc small = big_doc(1, 100, 1);
    BsonDoc large = big_doc(1, 200 * 1024, 2);
    BsonDoc medium = big_doc(1, 3000, 3);
    BsonDoc other = big_doc(2, 500, 4);
    cr_assert_eq(collection_insert(c, small.data, small.len, NULL, NULL), NOSQLITE_OK);
    cr_assert_eq(collection_insert(c, other.data, other.len, NULL, NULL), NOSQLITE_OK);
    uint64_t base_storage = collection_storage_size(c);

    BsonValue one = bson_int32(1);
    RecordLocation loc;
    cr_assert_eq(collection_locate_id(c, &one, &loc), NOSQLITE_OK);
    cr_assert_eq(collection_replace(c, &loc, large.data, large.len, NULL), NOSQLITE_OK, "inline -> overflow");
    expect_same(c, 1, &large);
    cr_assert_gt(collection_storage_size(c), base_storage + 200 * 1024);

    cr_assert_eq(collection_replace(c, &loc, medium.data, medium.len, NULL), NOSQLITE_OK, "overflow -> inline");
    expect_same(c, 1, &medium);
    cr_assert_eq(collection_storage_size(c), base_storage, "the overflow chain was freed");
    cr_assert_eq(collection_replace(c, &loc, small.data, small.len, NULL), NOSQLITE_OK);
    expect_same(c, 1, &small);
    expect_same(c, 2, &other);

    db_close(db);
    db = open_db();
    c = db_get_collection(db, "u");
    expect_same(c, 1, &small);
    expect_same(c, 2, &other);
    db_close(db);
    bson_doc_free(&small);
    bson_doc_free(&large);
    bson_doc_free(&medium);
    bson_doc_free(&other);
    remove(TEST_DB);
}

Test(overflow, dropping_a_collection_frees_its_overflow_pages)
{
    remove(TEST_DB);
    Database *db = open_db();
    Collection *c = NULL;
    db_create_collection(db, "a", &c, NULL);
    for (int i = 0; i < 3; i++) {
        BsonDoc d = big_doc(i, 100 * 1024, (uint8_t)i);
        cr_assert_eq(collection_insert(c, d.data, d.len, NULL, NULL), NOSQLITE_OK);
        bson_doc_free(&d);
    }
    db_close(db);
    uint64_t size_full = file_size();
    db = open_db();
    cr_assert_eq(db_drop_collection(db, "a", NULL), NOSQLITE_OK);
    cr_assert_eq(db_create_collection(db, "b", &c, NULL), NOSQLITE_OK);
    for (int i = 0; i < 3; i++) {
        BsonDoc d = big_doc(i, 100 * 1024, (uint8_t)i);
        cr_assert_eq(collection_insert(c, d.data, d.len, NULL, NULL), NOSQLITE_OK);
        bson_doc_free(&d);
    }
    db_close(db);
    cr_assert_eq(file_size(), size_full);
    remove(TEST_DB);
}
