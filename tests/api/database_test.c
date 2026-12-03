#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api/database.h"
#include "bson/json.h"
#include "core/storage/page.h"
#include "core/util/bytes.h"
#include "errors/storage_error.h"
#include "platform/platform.h"

static const char *TEST_DB = "test_database.nosqlite";

static Database *open_fresh(void)
{
    remove(TEST_DB);
    Database *db = NULL;
    cr_assert_eq(db_open(TEST_DB, &db), NOSQLITE_OK);
    cr_assert_not_null(db);
    return db;
}

static Database *reopen(Database *db)
{
    db_close(db);
    Database *again = NULL;
    cr_assert_eq(db_open(TEST_DB, &again), NOSQLITE_OK);
    return again;
}

static BsonDoc doc(const char *json)
{
    BsonDoc d = {0};
    JsonError err;
    cr_assert_eq(json_to_bson(json, strlen(json), &d, &err), NOSQLITE_OK, "%s: %s", json, err.message);
    return d;
}

static Collection *make_collection(Database *db, const char *name)
{
    Collection *c = NULL;
    cr_assert_eq(db_create_collection(db, name, &c, NULL), NOSQLITE_OK);
    return c;
}

/* Inserts JSON and returns the _id as {_id: value}. */
static BsonDoc insert(Collection *c, const char *json)
{
    BsonDoc d = doc(json);
    BsonDoc id = {0};
    NsError err;
    ns_error_clear(&err);
    cr_assert_eq(collection_insert(c, d.data, d.len, &id, &err), NOSQLITE_OK, "%s: %s", json, err.msg);
    bson_doc_free(&d);
    return id;
}

static BsonValue id_value(const BsonDoc *id)
{
    BsonValue v;
    cr_assert(bson_find(id->data, id->len, "_id", &v));
    return v;
}

static char *find_json(Collection *c, const BsonValue *id)
{
    BsonDoc found = {0};
    cr_assert_eq(collection_find_by_id(c, id, &found), NOSQLITE_OK);
    char *text = bson_to_json_string(found.data, found.len, JSON_RELAXED);
    bson_doc_free(&found);
    return text;
}

Test(database, open_creates_file_and_reopens)
{
    Database *db = open_fresh();
    cr_assert_eq(db_collection_count(db), 0);
    cr_assert_str_eq(db_name(db), "test_database");
    db = reopen(db);
    cr_assert_eq(db_collection_count(db), 0);
    db_close(db);
    remove(TEST_DB);
}

Test(database, open_rejects_non_database_file)
{
    remove(TEST_DB);
    FILE *f = fopen(TEST_DB, "wb");
    char junk[4096];
    memset(junk, 'J', sizeof(junk));
    fwrite(junk, 1, sizeof(junk), f);
    fclose(f);

    Database *db = NULL;
    cr_assert_eq(db_open(TEST_DB, &db), NOSQLITE_ERR_FILE_CORRUPTED);
    cr_assert_null(db);
    remove(TEST_DB);
}

Test(database, version_1_files_are_rejected_with_a_clear_message)
{
    remove(TEST_DB);
    uint8_t page[NOSQLITE_PAGE_SIZE] = {0};
    memcpy(page, "NOSQLITE", 8);
    put_u32(page + 8, 1); /* format version 1 */
    put_u32(page + 12, 1);
    FILE *f = fopen(TEST_DB, "wb");
    fwrite(page, 1, sizeof(page), f);
    fclose(f);

    Database *db = NULL;
    int rc = db_open(TEST_DB, &db);
    cr_assert_eq(rc, NOSQLITE_ERR_UNSUPPORTED_VERSION);
    cr_assert_null(db);
    cr_assert_not_null(strstr(nosqlite_strerror(rc), "v1"));
    remove(TEST_DB);
}

Test(database, collection_names_follow_mongodb_rules)
{
    Database *db = open_fresh();
    Collection *c = NULL;
    cr_assert_eq(db_create_collection(db, "users", &c, NULL), NOSQLITE_OK);
    cr_assert_str_eq(collection_name(c), "users");
    NsError err;
    cr_assert_eq(db_create_collection(db, "users", NULL, &err), NOSQLITE_ERR_ALREADY_EXISTS);
    cr_assert_eq(err.code, MONGO_NAMESPACE_EXISTS);
    const char *invalid[] = {"", "$cmd", "a$b", "system.users", ".hidden"};
    for (size_t i = 0; i < 5; i++) {
        cr_assert_eq(db_create_collection(db, invalid[i], NULL, &err), NOSQLITE_ERR_INVALID_ARGUMENT, "%s",
                     invalid[i]);
        cr_assert_eq(err.code, MONGO_INVALID_NAMESPACE);
    }
    char too_long[NOSQLITE_MAX_COLLECTION_NAME + 2];
    memset(too_long, 'x', sizeof(too_long));
    too_long[sizeof(too_long) - 1] = '\0';
    cr_assert_eq(db_create_collection(db, too_long, NULL, NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    /* Spaces, dots and unicode are fine inside a database file. */
    cr_assert_eq(db_create_collection(db, "with space", NULL, NULL), NOSQLITE_OK);
    cr_assert_eq(db_create_collection(db, "a.b", NULL, NULL), NOSQLITE_OK);
    cr_assert_eq(db_create_collection(db, "a\xC3\xA7\xC3\xA3o", NULL, NULL), NOSQLITE_OK);
    cr_assert_eq(db_collection_count(db), 4);
    cr_assert_eq(db_get_collection(db, "users"), c);
    cr_assert_null(db_get_collection(db, "nope"));
    db_close(db);
    remove(TEST_DB);
}

Test(database, insert_generates_an_object_id_placed_first)
{
    Database *db = open_fresh();
    Collection *c = make_collection(db, "people");
    BsonDoc id = insert(c, "{\"nome\":\"ana\",\"idade\":30}");
    BsonValue v = id_value(&id);
    cr_assert_eq(v.type, BSON_TYPE_OID);

    BsonDoc found = {0};
    cr_assert_eq(collection_find_by_id(c, &v, &found), NOSQLITE_OK);
    cr_assert_str_eq(bson_first_key(found.data, found.len), "_id");
    BsonValue name;
    cr_assert(bson_find(found.data, found.len, "nome", &name));
    cr_assert_str_eq(name.v.str.data, "ana");
    bson_doc_free(&found);

    BsonDoc id2 = insert(c, "{\"nome\":\"bob\"}");
    BsonValue v2 = id_value(&id2);
    cr_assert_neq(memcmp(v.v.oid, v2.v.oid, 12), 0);
    cr_assert_eq(collection_count(c), 2);
    bson_doc_free(&id);
    bson_doc_free(&id2);

    /* An explicit _id that is not first is moved to the front. */
    BsonDoc id3 = insert(c, "{\"a\":1,\"_id\":5,\"b\":2}");
    BsonValue five = bson_int32(5);
    char *text = find_json(c, &five);
    cr_assert_str_eq(text, "{\"_id\":5,\"a\":1,\"b\":2}");
    free(text);
    bson_doc_free(&id3);
    db_close(db);
    remove(TEST_DB);
}

Test(database, ids_of_every_kind)
{
    Database *db = open_fresh();
    Collection *c = make_collection(db, "ids");
    const char *docs[] = {
        "{\"_id\":7,\"k\":\"int\"}",
        "{\"_id\":\"text\",\"k\":\"string\"}",
        "{\"_id\":{\"a\":1,\"b\":[1,2]},\"k\":\"document\"}",
        "{\"_id\":{\"$oid\":\"507f1f77bcf86cd799439011\"},\"k\":\"oid\"}",
        "{\"_id\":2.5,\"k\":\"double\"}",
        "{\"_id\":true,\"k\":\"bool\"}",
        "{\"_id\":{\"$date\":\"2024-01-01T00:00:00Z\"},\"k\":\"date\"}",
        "{\"_id\":null,\"k\":\"null\"}",
        "{\"_id\":{\"$uuid\":\"00112233-4455-6677-8899-aabbccddeeff\"},\"k\":\"uuid\"}",
    };
    for (size_t i = 0; i < sizeof(docs) / sizeof(docs[0]); i++) {
        BsonDoc id = insert(c, docs[i]);
        bson_doc_free(&id);
    }
    cr_assert_eq(collection_count(c), sizeof(docs) / sizeof(docs[0]));

    db = reopen(db);
    c = db_get_collection(db, "ids");
    for (size_t i = 0; i < sizeof(docs) / sizeof(docs[0]); i++) {
        BsonDoc d = doc(docs[i]);
        BsonValue id;
        bson_find(d.data, d.len, "_id", &id);
        char *text = find_json(c, &id);
        char *expected = bson_to_json_string(d.data, d.len, JSON_RELAXED);
        cr_assert_str_eq(text, expected);
        free(text);
        free(expected);
        bson_doc_free(&d);
    }

    NsError err;
    BsonDoc bad = doc("{\"_id\":[1,2]}");
    cr_assert_eq(collection_insert(c, bad.data, bad.len, NULL, &err), NOSQLITE_ERR_DOC_INVALID);
    cr_assert_eq(err.code, MONGO_INVALID_ID_FIELD);
    cr_assert_not_null(strstr(err.msg, "array"));
    bson_doc_free(&bad);
    db_close(db);
    remove(TEST_DB);
}

Test(database, numeric_ids_are_normalized)
{
    Database *db = open_fresh();
    Collection *c = make_collection(db, "n");
    BsonDoc id = insert(c, "{\"_id\":1,\"v\":\"one\"}");
    bson_doc_free(&id);

    const char *same[] = {"{\"_id\":1.0}", "{\"_id\":{\"$numberLong\":\"1\"}}"};
    for (int i = 0; i < 2; i++) {
        BsonDoc d = doc(same[i]);
        NsError err;
        ns_error_clear(&err);
        cr_assert_eq(collection_insert(c, d.data, d.len, NULL, &err), NOSQLITE_ERR_DUPLICATE_KEY, "%s", same[i]);
        cr_assert_eq(err.code, MONGO_DUPLICATE_KEY);
        cr_assert_not_null(strstr(err.msg, "E11000 duplicate key error collection: test_database.n index: _id_"),
                           "%s", err.msg);
        cr_assert_gt(err.details_len, 0);
        BsonValue kv;
        cr_assert(bson_find_path(err.details, err.details_len, "keyValue._id", &kv));
        cr_assert(bson_find_path(err.details, err.details_len, "keyPattern._id", &kv));
        bson_doc_free(&d);
    }
    BsonValue as_long = bson_int64(1), as_double = bson_double(1.0);
    char *a = find_json(c, &as_long);
    char *b = find_json(c, &as_double);
    cr_assert_str_eq(a, "{\"_id\":1,\"v\":\"one\"}");
    cr_assert_str_eq(a, b);
    free(a);
    free(b);

    id = insert(c, "{\"_id\":1.5}");
    bson_doc_free(&id);
    id = insert(c, "{\"_id\":\"1\"}");
    bson_doc_free(&id);
    cr_assert_eq(collection_count(c), 3);
    db_close(db);
    remove(TEST_DB);
}

Test(database, arrays_and_subdocuments_persist)
{
    const char *json = "{\"_id\":{\"$oid\":\"64b7f0c2a1b2c3d4e5f60718\"},\"nome\":\"ana\","
                       "\"tags\":[\"a\",\"b\",{\"x\":[1,2,{\"y\":null}]}],"
                       "\"dono\":{\"nome\":\"bia\",\"desde\":{\"$date\":\"2020-05-01T10:00:00Z\"}}}";
    Database *db = open_fresh();
    Collection *c = make_collection(db, "docs");
    BsonDoc id = insert(c, json);
    db = reopen(db);
    c = db_get_collection(db, "docs");
    BsonValue v = id_value(&id);
    char *text = find_json(c, &v);
    cr_assert_str_eq(text, json);
    free(text);
    bson_doc_free(&id);
    db_close(db);
    remove(TEST_DB);
}

Test(database, invalid_documents_are_rejected)
{
    Database *db = open_fresh();
    Collection *c = make_collection(db, "docs");
    uint8_t garbage[10] = {1, 2, 3};
    NsError err;
    cr_assert_eq(collection_insert(c, garbage, sizeof(garbage), NULL, &err), NOSQLITE_ERR_DOC_INVALID);
    cr_assert_eq(err.code, MONGO_BAD_VALUE);
    cr_assert_eq(collection_count(c), 0);
    db_close(db);
    remove(TEST_DB);
}

Test(database, many_documents_span_multiple_pages)
{
    Database *db = open_fresh();
    Collection *c = make_collection(db, "bulk");
    enum { N = 1000 };
    char json[300];
    for (int i = 0; i < N; i++) {
        snprintf(json, sizeof(json), "{\"_id\":%d,\"name\":\"person-%d\",\"pad\":\"%0100d\"}", i, i, i);
        BsonDoc id = insert(c, json);
        bson_doc_free(&id);
    }
    cr_assert_eq(collection_count(c), N);
    db = reopen(db);
    c = db_get_collection(db, "bulk");
    cr_assert_eq(collection_count(c), N);
    for (int i = 0; i < N; i++) {
        BsonValue id = bson_int32(i);
        BsonDoc found = {0};
        cr_assert_eq(collection_find_by_id(c, &id, &found), NOSQLITE_OK, "id %d", i);
        BsonValue name;
        bson_find(found.data, found.len, "name", &name);
        char expected[32];
        snprintf(expected, sizeof(expected), "person-%d", i);
        cr_assert_str_eq(name.v.str.data, expected);
        bson_doc_free(&found);
    }
    db_close(db);
    remove(TEST_DB);
}

Test(database, delete_removes_document)
{
    Database *db = open_fresh();
    Collection *c = make_collection(db, "people");
    BsonDoc a = insert(c, "{\"nome\":\"ana\"}");
    BsonDoc b = insert(c, "{\"nome\":\"bob\"}");
    uint64_t size_two = collection_data_size(c);
    BsonValue va = id_value(&a), vb = id_value(&b);

    cr_assert_eq(collection_delete_by_id(c, &va), NOSQLITE_OK);
    BsonDoc found = {0};
    cr_assert_eq(collection_find_by_id(c, &va, &found), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(collection_delete_by_id(c, &va), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(collection_find_by_id(c, &vb, &found), NOSQLITE_OK);
    bson_doc_free(&found);
    cr_assert_eq(collection_count(c), 1);
    cr_assert_lt(collection_data_size(c), size_two);
    bson_doc_free(&a);
    bson_doc_free(&b);
    db_close(db);
    remove(TEST_DB);
}

static uint64_t file_size(void)
{
    uint64_t size = 0;
    plat_path_size(TEST_DB, &size);
    return size;
}

Test(database, deleting_everything_releases_pages_for_reuse)
{
    Database *db = open_fresh();
    Collection *c = make_collection(db, "bulk");
    enum { N = 300 };
    char json[400];
    for (int i = 0; i < N; i++) {
        snprintf(json, sizeof(json), "{\"_id\":%d,\"pad\":\"%0200d\"}", i, i);
        BsonDoc id = insert(c, json);
        bson_doc_free(&id);
    }
    db = reopen(db);
    uint64_t size_full = file_size();
    c = db_get_collection(db, "bulk");
    for (int i = 0; i < N; i++) {
        BsonValue id = bson_int32(i);
        cr_assert_eq(collection_delete_by_id(c, &id), NOSQLITE_OK);
    }
    cr_assert_eq(collection_count(c), 0);
    for (int i = 0; i < N; i++) {
        snprintf(json, sizeof(json), "{\"_id\":%d,\"pad\":\"%0200d\"}", i, i);
        BsonDoc id = insert(c, json);
        bson_doc_free(&id);
    }
    db_close(db);
    cr_assert_eq(file_size(), size_full, "pages must come from the free list");
    remove(TEST_DB);
}

Test(database, replace_keeps_the_id)
{
    Database *db = open_fresh();
    Collection *c = make_collection(db, "r");
    BsonDoc id = insert(c, "{\"_id\":1,\"v\":1}");
    bson_doc_free(&id);
    BsonValue one = bson_int32(1);
    RecordLocation loc;
    cr_assert_eq(collection_locate_id(c, &one, &loc), NOSQLITE_OK);

    BsonDoc next = doc("{\"_id\":1,\"v\":2,\"extra\":[1,2,3]}");
    cr_assert_eq(collection_replace(c, &loc, next.data, next.len, NULL), NOSQLITE_OK);
    char *text = find_json(c, &one);
    cr_assert_str_eq(text, "{\"_id\":1,\"v\":2,\"extra\":[1,2,3]}");
    free(text);
    bson_doc_free(&next);

    NsError err;
    BsonDoc other = doc("{\"_id\":2,\"v\":3}");
    cr_assert_eq(collection_replace(c, &loc, other.data, other.len, &err), NOSQLITE_ERR_BAD_QUERY);
    cr_assert_eq(err.code, MONGO_IMMUTABLE_FIELD);
    bson_doc_free(&other);
    db_close(db);
    remove(TEST_DB);
}

static int count_visitor(const uint8_t *d, size_t len, void *ctx)
{
    (void)d;
    (void)len;
    (*(int *)ctx)++;
    return 0;
}

static int stop_after_two(const uint8_t *d, size_t len, void *ctx)
{
    (void)d;
    (void)len;
    return ++(*(int *)ctx) >= 2;
}

Test(database, scan_visits_live_documents_and_can_stop)
{
    Database *db = open_fresh();
    Collection *c = make_collection(db, "scan");
    char json[400];
    for (int i = 0; i < 40; i++) {
        snprintf(json, sizeof(json), "{\"_id\":%d,\"pad\":\"%0300d\"}", i, i);
        BsonDoc id = insert(c, json);
        bson_doc_free(&id);
    }
    BsonValue five = bson_int32(5), seventeen = bson_int32(17);
    collection_delete_by_id(c, &five);
    collection_delete_by_id(c, &seventeen);

    int visited = 0;
    cr_assert_eq(collection_scan(c, count_visitor, &visited), NOSQLITE_OK);
    cr_assert_eq(visited, 38);
    visited = 0;
    cr_assert_eq(collection_scan(c, stop_after_two, &visited), NOSQLITE_OK);
    cr_assert_eq(visited, 2);
    db_close(db);
    remove(TEST_DB);
}

Test(database, collections_are_isolated_and_persist)
{
    Database *db = open_fresh();
    Collection *users = make_collection(db, "users");
    Collection *logs = make_collection(db, "logs");
    BsonDoc a = insert(users, "{\"_id\":1,\"n\":\"ana\"}");
    BsonDoc b = insert(logs, "{\"_id\":2,\"n\":\"boot\"}");
    bson_doc_free(&a);
    bson_doc_free(&b);

    db = reopen(db);
    cr_assert_eq(db_collection_count(db), 2);
    users = db_get_collection(db, "users");
    logs = db_get_collection(db, "logs");
    BsonValue one = bson_int32(1), two = bson_int32(2);
    BsonDoc found = {0};
    cr_assert_eq(collection_find_by_id(users, &one, &found), NOSQLITE_OK);
    bson_doc_free(&found);
    cr_assert_eq(collection_find_by_id(logs, &one, &found), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(collection_find_by_id(logs, &two, &found), NOSQLITE_OK);
    bson_doc_free(&found);

    cr_assert_eq(db_drop_collection(db, "users", NULL), NOSQLITE_OK);
    NsError err;
    cr_assert_eq(db_drop_collection(db, "users", &err), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(err.code, MONGO_NAMESPACE_NOT_FOUND);
    Collection *third = make_collection(db, "third");
    a = insert(third, "{\"_id\":3}");
    bson_doc_free(&a);
    db = reopen(db);
    cr_assert_eq(db_collection_count(db), 2);
    cr_assert_null(db_get_collection(db, "users"));
    cr_assert_eq(collection_count(db_get_collection(db, "third")), 1);
    cr_assert_eq(collection_count(db_get_collection(db, "logs")), 1);
    db_close(db);
    remove(TEST_DB);
}

Test(database, invalid_arguments)
{
    Database *db = NULL;
    cr_assert_eq(db_open(NULL, &db), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(db_open(TEST_DB, NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(collection_insert(NULL, NULL, 0, NULL, NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(collection_delete_by_id(NULL, NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(collection_count(NULL), 0);
    db_close(NULL);
}
