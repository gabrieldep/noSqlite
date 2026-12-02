#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api/database.h"
#include "core/storage/page.h"
#include "errors/storage_error.h"

static const char *TEST_DB = "test_database.db";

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

static void make_doc(uint8_t **doc, size_t *len, const char *name, int32_t age, size_t pad)
{
    DocBuilder b;
    doc_builder_init(&b);
    doc_builder_add_string(&b, "name", name);
    doc_builder_add_int32(&b, "age", age);
    if (pad > 0) {
        char *filler = malloc(pad + 1);
        memset(filler, 'p', pad);
        filler[pad] = '\0';
        doc_builder_add_string(&b, "pad", filler);
        free(filler);
    }
    cr_assert_eq(doc_builder_finish(&b, doc, len), NOSQLITE_OK);
    doc_builder_free(&b);
}

static Uuid insert_person(Collection *c, const char *name, int32_t age, size_t pad)
{
    uint8_t *doc;
    size_t len;
    make_doc(&doc, &len, name, age, pad);
    Uuid id;
    cr_assert_eq(collection_insert(c, doc, len, &id), NOSQLITE_OK);
    free(doc);
    return id;
}

static void expect_person(Collection *c, const Uuid *id, const char *name, int32_t age)
{
    uint8_t *doc;
    size_t len;
    cr_assert_eq(collection_find_by_id(c, id, &doc, &len), NOSQLITE_OK);
    DocValue v;
    cr_assert_eq(doc_get(doc, len, "name", &v), NOSQLITE_OK);
    cr_assert_str_eq(v.as.str.data, name);
    cr_assert_eq(doc_get(doc, len, "age", &v), NOSQLITE_OK);
    cr_assert_eq(v.as.i32, age);
    Uuid stored;
    cr_assert_eq(doc_get_id(doc, len, &stored), NOSQLITE_OK);
    cr_assert(uuid_equals(&stored, id));
    free(doc);
}

Test(database, open_creates_file_and_reopens)
{
    Database *db = open_fresh();
    cr_assert_eq(db_collection_count(db), 0);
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

Test(database, create_collection_validates_names)
{
    Database *db = open_fresh();
    Collection *c = NULL;
    cr_assert_eq(db_create_collection(db, "users", &c), NOSQLITE_OK);
    cr_assert_str_eq(collection_name(c), "users");
    cr_assert_eq(db_create_collection(db, "users", NULL), NOSQLITE_ERR_ALREADY_EXISTS);
    cr_assert_eq(db_create_collection(db, "", NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(db_create_collection(db, "bad name", NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(db_create_collection(db, "a/b", NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    char too_long[40];
    memset(too_long, 'x', sizeof(too_long));
    too_long[sizeof(too_long) - 1] = '\0';
    cr_assert_eq(db_create_collection(db, too_long, NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(db_collection_count(db), 1);
    cr_assert_eq(db_get_collection(db, "users"), c);
    cr_assert_null(db_get_collection(db, "nope"));
    db_close(db);
    remove(TEST_DB);
}

Test(database, insert_and_find_by_id)
{
    Database *db = open_fresh();
    Collection *c;
    db_create_collection(db, "people", &c);
    Uuid ana = insert_person(c, "ana", 30, 0);
    Uuid bob = insert_person(c, "bob", 41, 0);
    cr_assert_not(uuid_equals(&ana, &bob));
    cr_assert_eq(collection_count(c), 2);
    expect_person(c, &ana, "ana", 30);
    expect_person(c, &bob, "bob", 41);

    Uuid missing;
    uuid_generate(&missing);
    uint8_t *doc;
    size_t len;
    cr_assert_eq(collection_find_by_id(c, &missing, &doc, &len), NOSQLITE_ERR_NOT_FOUND);
    db_close(db);
    remove(TEST_DB);
}

Test(database, explicit_id_is_kept_and_duplicates_rejected)
{
    Database *db = open_fresh();
    Collection *c;
    db_create_collection(db, "things", &c);

    Uuid id;
    uuid_generate(&id);
    DocBuilder b;
    doc_builder_init(&b);
    doc_builder_add_uuid(&b, "_id", &id);
    doc_builder_add_string(&b, "name", "x");
    doc_builder_add_int32(&b, "age", 1);
    uint8_t *doc;
    size_t len;
    doc_builder_finish(&b, &doc, &len);
    doc_builder_free(&b);

    Uuid got;
    cr_assert_eq(collection_insert(c, doc, len, &got), NOSQLITE_OK);
    cr_assert(uuid_equals(&id, &got));
    cr_assert_eq(collection_insert(c, doc, len, NULL), NOSQLITE_ERR_ALREADY_EXISTS);
    cr_assert_eq(collection_count(c), 1);
    free(doc);
    db_close(db);
    remove(TEST_DB);
}

Test(database, invalid_and_oversized_documents_are_rejected)
{
    Database *db = open_fresh();
    Collection *c;
    db_create_collection(db, "docs", &c);

    uint8_t garbage[10] = {1, 2, 3};
    cr_assert_eq(collection_insert(c, garbage, sizeof(garbage), NULL), NOSQLITE_ERR_DOC_INVALID);

    uint8_t *doc;
    size_t len;
    make_doc(&doc, &len, "huge", 1, NOSQLITE_PAGE_SIZE);
    cr_assert_eq(collection_insert(c, doc, len, NULL), NOSQLITE_ERR_DOC_TOO_LARGE);
    free(doc);
    cr_assert_eq(collection_count(c), 0);

    /* Largest document that still fits must be accepted. */
    /* Document size is 38 + pad bytes; the generated _id adds 21 more.
     * 59 + 4021 == NOSQLITE_MAX_DOC_SIZE exactly. */
    make_doc(&doc, &len, "fit", 1, 4022);
    cr_assert_eq(collection_insert(c, doc, len, NULL), NOSQLITE_ERR_DOC_TOO_LARGE);
    free(doc);
    make_doc(&doc, &len, "fit", 1, 4021);
    cr_assert_eq(len + 21, NOSQLITE_MAX_DOC_SIZE);
    cr_assert_eq(collection_insert(c, doc, len, NULL), NOSQLITE_OK);
    free(doc);
    db_close(db);
    remove(TEST_DB);
}

Test(database, many_documents_span_multiple_pages)
{
    Database *db = open_fresh();
    Collection *c;
    db_create_collection(db, "bulk", &c);

    enum { N = 1000 };
    static Uuid ids[N];
    char name[32];
    for (int i = 0; i < N; i++) {
        snprintf(name, sizeof(name), "person-%d", i);
        ids[i] = insert_person(c, name, i, 100);
    }
    cr_assert_eq(collection_count(c), N);
    for (int i = 0; i < N; i++) {
        snprintf(name, sizeof(name), "person-%d", i);
        expect_person(c, &ids[i], name, i);
    }
    db_close(db);
    remove(TEST_DB);
}

Test(database, delete_removes_document)
{
    Database *db = open_fresh();
    Collection *c;
    db_create_collection(db, "people", &c);
    Uuid ana = insert_person(c, "ana", 30, 0);
    Uuid bob = insert_person(c, "bob", 41, 0);

    cr_assert_eq(collection_delete(c, &ana), NOSQLITE_OK);
    uint8_t *doc;
    size_t len;
    cr_assert_eq(collection_find_by_id(c, &ana, &doc, &len), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(collection_delete(c, &ana), NOSQLITE_ERR_NOT_FOUND);
    expect_person(c, &bob, "bob", 41);
    cr_assert_eq(collection_count(c), 1);
    db_close(db);
    remove(TEST_DB);
}

Test(database, deleting_everything_releases_pages_for_reuse)
{
    Database *db = open_fresh();
    Collection *c;
    db_create_collection(db, "bulk", &c);

    enum { N = 300 };
    static Uuid ids[N];
    for (int i = 0; i < N; i++) {
        ids[i] = insert_person(c, "n", i, 200);
    }
    long size_full;
    db_close(db);
    FILE *f = fopen(TEST_DB, "rb");
    fseek(f, 0, SEEK_END);
    size_full = ftell(f);
    fclose(f);

    cr_assert_eq(db_open(TEST_DB, &db), NOSQLITE_OK);
    c = db_get_collection(db, "bulk");
    for (int i = 0; i < N; i++) {
        cr_assert_eq(collection_delete(c, &ids[i]), NOSQLITE_OK);
    }
    cr_assert_eq(collection_count(c), 0);

    /* Re-insert the same volume: file must not grow (pages come from the free list). */
    for (int i = 0; i < N; i++) {
        insert_person(c, "n", i, 200);
    }
    db_close(db);
    f = fopen(TEST_DB, "rb");
    fseek(f, 0, SEEK_END);
    long size_after = ftell(f);
    fclose(f);
    cr_assert_eq(size_after, size_full);
    remove(TEST_DB);
}

Test(database, data_persists_after_reopen)
{
    Database *db = open_fresh();
    Collection *users, *logs;
    db_create_collection(db, "users", &users);
    db_create_collection(db, "logs", &logs);

    Uuid ana = insert_person(users, "ana", 30, 0);
    Uuid bob = insert_person(users, "bob", 41, 0);
    Uuid entry = insert_person(logs, "boot", 1, 0);
    cr_assert_eq(collection_delete(users, &bob), NOSQLITE_OK);

    db = reopen(db);
    cr_assert_eq(db_collection_count(db), 2);
    users = db_get_collection(db, "users");
    logs = db_get_collection(db, "logs");
    cr_assert_not_null(users);
    cr_assert_not_null(logs);
    cr_assert_eq(collection_count(users), 1);
    cr_assert_eq(collection_count(logs), 1);
    expect_person(users, &ana, "ana", 30);
    expect_person(logs, &entry, "boot", 1);

    uint8_t *doc;
    size_t len;
    cr_assert_eq(collection_find_by_id(users, &bob, &doc, &len), NOSQLITE_ERR_NOT_FOUND);
    /* A document stored in one collection is not visible in another. */
    cr_assert_eq(collection_find_by_id(logs, &ana, &doc, &len), NOSQLITE_ERR_NOT_FOUND);

    /* New collections keep getting fresh ids after a reopen. */
    Collection *third;
    cr_assert_eq(db_create_collection(db, "third", &third), NOSQLITE_OK);
    Uuid t = insert_person(third, "t", 3, 0);
    db = reopen(db);
    expect_person(db_get_collection(db, "third"), &t, "t", 3);
    expect_person(db_get_collection(db, "users"), &ana, "ana", 30);
    db_close(db);
    remove(TEST_DB);
}

Test(database, large_collection_persists_across_pages)
{
    Database *db = open_fresh();
    Collection *c;
    db_create_collection(db, "bulk", &c);
    enum { N = 500 };
    static Uuid ids[N];
    for (int i = 0; i < N; i++) {
        ids[i] = insert_person(c, "bulk", i, 150);
    }
    for (int i = 0; i < N; i += 3) {
        cr_assert_eq(collection_delete(c, &ids[i]), NOSQLITE_OK);
    }

    db = reopen(db);
    c = db_get_collection(db, "bulk");
    size_t expected = N - (N + 2) / 3;
    cr_assert_eq(collection_count(c), expected);
    for (int i = 0; i < N; i++) {
        uint8_t *doc;
        size_t len;
        int rc = collection_find_by_id(c, &ids[i], &doc, &len);
        if (i % 3 == 0) {
            cr_assert_eq(rc, NOSQLITE_ERR_NOT_FOUND);
        } else {
            cr_assert_eq(rc, NOSQLITE_OK);
            free(doc);
        }
    }
    db_close(db);
    remove(TEST_DB);
}

static int count_visitor(const uint8_t *doc, size_t len, void *ctx)
{
    (void)doc;
    (void)len;
    (*(int *)ctx)++;
    return 0;
}

static int stop_after_two(const uint8_t *doc, size_t len, void *ctx)
{
    (void)doc;
    (void)len;
    return ++(*(int *)ctx) >= 2;
}

Test(database, scan_visits_live_documents_and_can_stop)
{
    Database *db = open_fresh();
    Collection *c;
    db_create_collection(db, "scan", &c);
    Uuid ids[40];
    for (int i = 0; i < 40; i++) {
        ids[i] = insert_person(c, "s", i, 300);
    }
    collection_delete(c, &ids[5]);
    collection_delete(c, &ids[17]);

    int visited = 0;
    cr_assert_eq(collection_scan(c, count_visitor, &visited), NOSQLITE_OK);
    cr_assert_eq(visited, 38);

    visited = 0;
    cr_assert_eq(collection_scan(c, stop_after_two, &visited), NOSQLITE_OK);
    cr_assert_eq(visited, 2);
    db_close(db);
    remove(TEST_DB);
}

Test(database, invalid_arguments)
{
    Database *db = NULL;
    cr_assert_eq(db_open(NULL, &db), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(db_open(TEST_DB, NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(collection_insert(NULL, NULL, 0, NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(collection_delete(NULL, NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(collection_count(NULL), 0);
    db_close(NULL);
}
