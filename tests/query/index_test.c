#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api/database.h"
#include "bson/json.h"
#include "query/query.h"

static const char *TEST_DB = "test_index.nosqlite";
static Database *db;
static Collection *c;

static BsonDoc parse(const char *json)
{
    BsonDoc d = {0};
    JsonError err;
    cr_assert_eq(json_to_bson(json, strlen(json), &d, &err), NOSQLITE_OK, "%s: %s", json, err.message);
    return d;
}

static int insert(const char *json, NsError *err)
{
    BsonDoc d = parse(json);
    int rc = collection_insert(c, d.data, d.len, NULL, err);
    bson_doc_free(&d);
    return rc;
}

static void insert_ok(const char *json)
{
    NsError err;
    cr_assert_eq(insert(json, &err), NOSQLITE_OK, "%s: %s", json, err.msg);
}

static int create_index(const char *key_json, const char *name, bool unique, bool sparse, NsError *err)
{
    BsonDoc key = parse(key_json);
    char *generated = NULL;
    if (name == NULL) {
        index_default_name(key.data, key.len, &generated);
    }
    IndexSpec spec = {.name = name != NULL ? (char *)name : generated, .key = key, .unique = unique, .sparse = sparse};
    int rc = collection_create_index(c, &spec, NULL, err);
    free(generated);
    bson_doc_free(&key);
    return rc;
}

static void setup(void)
{
    remove(TEST_DB);
    cr_assert_eq(db_open(TEST_DB, &db), NOSQLITE_OK);
    cr_assert_eq(db_create_collection(db, "c", &c, NULL), NOSQLITE_OK);
}

static void teardown(void)
{
    db_close(db);
    remove(TEST_DB);
}

TestSuite(index, .init = setup, .fini = teardown);

typedef struct Result {
    char ids[512];
    FindStats stats;
} Result;

static Result query(const char *filter, const char *sort, int64_t limit, const char *hint)
{
    BsonDoc f = parse(filter), s = {0}, h = {0};
    if (sort != NULL) s = parse(sort);
    if (hint != NULL) h = parse(hint);
    FindOptions o = {.filter = f.data, .filter_len = f.len, .sort = s.data, .sort_len = s.len, .limit = limit,
                     .hint = h.data, .hint_len = h.len};
    FindCursor *cur = NULL;
    NsError err;
    cr_assert_eq(collection_find(c, &o, &cur, &err), NOSQLITE_OK, "%s: %s", filter, err.msg);
    Result r;
    memset(&r, 0, sizeof(r));
    r.stats = *find_cursor_stats(cur);
    BsonDoc d;
    size_t pos = 0;
    while (find_cursor_next(cur, c, &d, NULL) == 1) {
        BsonValue id;
        bson_find(d.data, d.len, "_id", &id);
        pos += (size_t)snprintf(r.ids + pos, sizeof(r.ids) - pos, pos ? ",%d" : "%d", id.v.i32);
        bson_doc_free(&d);
    }
    find_cursor_close(cur);
    bson_doc_free(&f);
    bson_doc_free(&s);
    bson_doc_free(&h);
    return r;
}

Test(index, create_list_and_drop)
{
    NsError err;
    cr_assert_eq(create_index("{\"nome\":1}", NULL, false, false, &err), NOSQLITE_OK, "%s", err.msg);
    cr_assert_eq(collection_index_count(c), 1);
    cr_assert_str_eq(sindex_spec(collection_index_at(c, 0))->name, "nome_1");
    cr_assert_eq(create_index("{\"nome\":1}", NULL, false, false, &err), NOSQLITE_OK, "same index again is fine");
    cr_assert_eq(collection_index_count(c), 1);
    cr_assert_eq(create_index("{\"a\":1,\"b\":-1}", NULL, false, false, &err), NOSQLITE_OK);
    cr_assert_not_null(collection_find_index(c, "a_1_b_-1"));

    cr_assert_eq(create_index("{\"x\":1}", "nome_1", false, false, &err), NOSQLITE_ERR_BAD_QUERY);
    cr_assert_eq(err.code, MONGO_INDEX_KEY_SPECS_CONFLICT);
    cr_assert_eq(create_index("{\"nome\":1}", "outro", false, false, &err), NOSQLITE_ERR_BAD_QUERY);
    cr_assert_eq(err.code, MONGO_INDEX_OPTIONS_CONFLICT);
    cr_assert_eq(create_index("{\"t\":\"text\"}", NULL, false, false, &err), NOSQLITE_ERR_BAD_QUERY);
    cr_assert_eq(err.code, MONGO_CANNOT_CREATE_INDEX);
    cr_assert_eq(create_index("{\"t\":0}", "t0", false, false, &err), NOSQLITE_ERR_BAD_QUERY);
    cr_assert_eq(create_index("{\"_id\":1}", "_id_", false, false, &err), NOSQLITE_OK);
    cr_assert_eq(collection_index_count(c), 2);

    cr_assert_eq(collection_drop_index(c, "_id_", &err), NOSQLITE_ERR_BAD_QUERY);
    cr_assert_eq(err.code, MONGO_INVALID_OPTIONS);
    cr_assert_eq(collection_drop_index(c, "nope", &err), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(err.code, MONGO_INDEX_NOT_FOUND);
    cr_assert_eq(collection_drop_index(c, "nome_1", &err), NOSQLITE_OK);
    cr_assert_eq(collection_index_count(c), 1);
    cr_assert_eq(collection_drop_index(c, "*", &err), NOSQLITE_OK);
    cr_assert_eq(collection_index_count(c), 0);
}

Test(index, unique_indexes_reject_duplicates)
{
    NsError err;
    cr_assert_eq(create_index("{\"email\":1}", NULL, true, false, &err), NOSQLITE_OK);
    insert_ok("{\"_id\":1,\"email\":\"a@x\"}");
    cr_assert_eq(insert("{\"_id\":2,\"email\":\"a@x\"}", &err), NOSQLITE_ERR_DUPLICATE_KEY);
    cr_assert_eq(err.code, MONGO_DUPLICATE_KEY);
    cr_assert_not_null(strstr(err.msg, "index: email_1 dup key: { email: \"a@x\" }"), "%s", err.msg);
    BsonValue kv;
    cr_assert(bson_find_path(err.details, err.details_len, "keyValue.email", &kv));
    cr_assert(bson_find_path(err.details, err.details_len, "keyPattern.email", &kv));
    cr_assert_eq(collection_count(c), 1, "the failed insert left nothing behind");

    /* A missing field counts as null: only one document may lack it. */
    insert_ok("{\"_id\":3}");
    cr_assert_eq(insert("{\"_id\":4}", &err), NOSQLITE_ERR_DUPLICATE_KEY);

    /* Updates are checked too. */
    insert_ok("{\"_id\":5,\"email\":\"b@x\"}");
    BsonDoc f = parse("{\"_id\":5}"), u = parse("{\"$set\":{\"email\":\"a@x\"}}");
    UpdateResult r;
    cr_assert_eq(collection_update(c, f.data, f.len, u.data, u.len, false, false, &r, &err), NOSQLITE_ERR_DUPLICATE_KEY);
    bson_doc_free(&f);
    bson_doc_free(&u);

    /* Creating a unique index over duplicated data fails and leaves no index. */
    insert_ok("{\"_id\":6,\"email\":\"6@x\",\"tipo\":\"x\"}");
    insert_ok("{\"_id\":7,\"email\":\"7@x\",\"tipo\":\"x\"}");
    cr_assert_eq(create_index("{\"tipo\":1}", NULL, true, true, &err), NOSQLITE_ERR_DUPLICATE_KEY);
    cr_assert_null(collection_find_index(c, "tipo_1"));
}

Test(index, sparse_unique_allows_many_missing)
{
    NsError err;
    cr_assert_eq(create_index("{\"cpf\":1}", NULL, true, true, &err), NOSQLITE_OK);
    insert_ok("{\"_id\":1}");
    insert_ok("{\"_id\":2}");
    insert_ok("{\"_id\":3,\"cpf\":\"1\"}");
    cr_assert_eq(insert("{\"_id\":4,\"cpf\":\"1\"}", &err), NOSQLITE_ERR_DUPLICATE_KEY);
    cr_assert_eq(sindex_entry_count(collection_find_index(c, "cpf_1")), 1);
}

Test(index, the_planner_uses_indexes)
{
    char json[128];
    for (int i = 0; i < 1000; i++) {
        snprintf(json, sizeof(json), "{\"_id\":%d,\"k\":%d,\"g\":%d,\"s\":\"v%04d\"}", i, i, i % 10, i);
        insert_ok(json);
    }
    Result scan = query("{\"k\":500}", NULL, 0, NULL);
    cr_assert_str_eq(scan.ids, "500");
    cr_assert_eq(scan.stats.docs_examined, 1000);
    cr_assert_str_eq(scan.stats.index_used, "");

    NsError err;
    cr_assert_eq(create_index("{\"k\":1}", NULL, false, false, &err), NOSQLITE_OK);
    Result r = query("{\"k\":500}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "500");
    cr_assert_eq(r.stats.docs_examined, 1);
    cr_assert_eq(r.stats.keys_examined, 1);
    cr_assert_str_eq(r.stats.index_used, "k_1");

    r = query("{\"k\":{\"$gte\":10,\"$lt\":15}}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "10,11,12,13,14");
    cr_assert_eq(r.stats.docs_examined, 5);
    r = query("{\"k\":{\"$in\":[3,1,2]}}", NULL, 0, NULL);
    cr_assert_eq(r.stats.docs_examined, 3);
    r = query("{\"k\":{\"$gt\":997}}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "998,999");
    cr_assert_eq(r.stats.docs_examined, 2);
    r = query("{\"_id\":42}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "42");
    cr_assert_eq(r.stats.docs_examined, 1);
    cr_assert_str_eq(r.stats.index_used, "_id_");
    r = query("{\"_id\":{\"$in\":[1,5,1]}}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "1,5");

    /* Sorting by the indexed field: no in-memory sort, limit stops early. */
    r = query("{}", "{\"k\":-1}", 3, NULL);
    cr_assert_str_eq(r.ids, "999,998,997");
    cr_assert_eq(r.stats.docs_examined, 3);
    r = query("{\"k\":{\"$lt\":5}}", "{\"k\":1}", 0, NULL);
    cr_assert_str_eq(r.ids, "0,1,2,3,4");

    /* Other filters still apply on top of the index. */
    r = query("{\"k\":{\"$gte\":100,\"$lt\":200},\"g\":3}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "103,113,123,133,143,153,163,173,183,193");
    cr_assert_eq(r.stats.docs_examined, 100);

    /* A hint forces an index; $natural forces a scan. */
    cr_assert_eq(create_index("{\"g\":1}", NULL, false, false, &err), NOSQLITE_OK);
    r = query("{\"g\":3,\"k\":{\"$lt\":50}}", NULL, 0, "{\"$hint\":\"g_1\"}");
    cr_assert_str_eq(r.stats.index_used, "g_1");
    cr_assert_str_eq(r.ids, "3,13,23,33,43");
    r = query("{\"k\":7}", NULL, 0, "{\"$hint\":{\"$natural\":1}}");
    cr_assert_eq(r.stats.docs_examined, 1000);
}

Test(index, range_scans_keep_type_bracketing)
{
    NsError err;
    cr_assert_eq(create_index("{\"v\":1}", NULL, false, false, &err), NOSQLITE_OK);
    insert_ok("{\"_id\":1,\"v\":5}");
    insert_ok("{\"_id\":2,\"v\":\"7\"}");
    insert_ok("{\"_id\":3,\"v\":7.5}");
    insert_ok("{\"_id\":4,\"v\":null}");
    insert_ok("{\"_id\":5}");
    insert_ok("{\"_id\":6,\"v\":{\"$date\":\"2020-01-01T00:00:00Z\"}}");
    Result r = query("{\"v\":{\"$gt\":5}}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "3");
    r = query("{\"v\":{\"$lt\":100}}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "1,3");
    r = query("{\"v\":{\"$gte\":\"0\"}}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "2");
    r = query("{\"v\":null}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "4,5");
}

Test(index, indexes_follow_updates_and_deletes)
{
    NsError err;
    cr_assert_eq(create_index("{\"k\":1}", NULL, false, false, &err), NOSQLITE_OK);
    insert_ok("{\"_id\":1,\"k\":10}");
    insert_ok("{\"_id\":2,\"k\":20}");
    BsonDoc f = parse("{\"_id\":1}"), u = parse("{\"$set\":{\"k\":30}}");
    UpdateResult ur;
    cr_assert_eq(collection_update(c, f.data, f.len, u.data, u.len, false, false, &ur, &err), NOSQLITE_OK);
    bson_doc_free(&f);
    bson_doc_free(&u);
    cr_assert_str_eq(query("{\"k\":10}", NULL, 0, NULL).ids, "");
    cr_assert_str_eq(query("{\"k\":30}", NULL, 0, NULL).ids, "1");

    /* Growing a document moves it: the index must point at the new place. */
    size_t n = 6000;
    char *big = malloc(n + 64);
    int len = snprintf(big, n + 64, "{\"$set\":{\"pad\":\"");
    memset(big + len, 'p', n);
    strcpy(big + len + n, "\"}}");
    f = parse("{\"_id\":2}");
    u = parse(big);
    free(big);
    cr_assert_eq(collection_update(c, f.data, f.len, u.data, u.len, false, false, &ur, &err), NOSQLITE_OK);
    bson_doc_free(&f);
    bson_doc_free(&u);
    Result r = query("{\"k\":20}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "2");
    cr_assert_str_eq(r.stats.index_used, "k_1");

    int64_t deleted;
    f = parse("{\"k\":30}");
    cr_assert_eq(collection_delete(c, f.data, f.len, 0, &deleted, &err), NOSQLITE_OK);
    bson_doc_free(&f);
    cr_assert_eq(deleted, 1);
    cr_assert_str_eq(query("{\"k\":30}", NULL, 0, NULL).ids, "");
    cr_assert_eq(sindex_entry_count(collection_find_index(c, "k_1")), 1);
}

Test(index, multikey_indexes)
{
    NsError err;
    cr_assert_eq(create_index("{\"tags\":1}", NULL, false, false, &err), NOSQLITE_OK);
    insert_ok("{\"_id\":1,\"tags\":[\"a\",\"b\",\"a\"]}");
    insert_ok("{\"_id\":2,\"tags\":[\"b\",\"c\"]}");
    insert_ok("{\"_id\":3,\"tags\":\"a\"}");
    cr_assert(sindex_is_multikey(collection_find_index(c, "tags_1")));
    Result r = query("{\"tags\":\"a\"}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "1,3");
    cr_assert_str_eq(r.stats.index_used, "tags_1");
    r = query("{\"tags\":{\"$gte\":\"a\"}}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "1,3,2", "each document once even with several keys");
    /* Multikey indexes do not provide sort order (arrays sort by min/max). */
    r = query("{}", "{\"tags\":-1}", 0, NULL);
    cr_assert_str_eq(r.ids, "2,1,3");

    cr_assert_eq(create_index("{\"x\":1,\"y\":1}", NULL, false, false, &err), NOSQLITE_OK);
    cr_assert_eq(insert("{\"_id\":9,\"x\":[1,2],\"y\":[3,4]}", &err), NOSQLITE_ERR_BAD_QUERY);
    cr_assert_eq(err.code, MONGO_CANNOT_INDEX_PARALLEL_ARRAYS);
    insert_ok("{\"_id\":10,\"x\":[1,2],\"y\":3}");
}

Test(index, compound_indexes_and_sort_directions)
{
    NsError err;
    cr_assert_eq(create_index("{\"a\":1,\"b\":-1}", NULL, false, false, &err), NOSQLITE_OK);
    insert_ok("{\"_id\":1,\"a\":1,\"b\":1}");
    insert_ok("{\"_id\":2,\"a\":1,\"b\":2}");
    insert_ok("{\"_id\":3,\"a\":0,\"b\":5}");
    insert_ok("{\"_id\":4,\"a\":2,\"b\":0}");
    Result r = query("{}", "{\"a\":1,\"b\":-1}", 0, NULL);
    cr_assert_str_eq(r.ids, "3,2,1,4");
    cr_assert_str_eq(r.stats.index_used, "a_1_b_-1");
    r = query("{}", "{\"a\":-1,\"b\":1}", 0, NULL);
    cr_assert_str_eq(r.ids, "4,1,2,3");
    cr_assert_str_eq(r.stats.index_used, "a_1_b_-1");
    r = query("{}", "{\"a\":1,\"b\":1}", 0, NULL);
    cr_assert_str_eq(r.ids, "3,1,2,4", "directions that do not match the index sort in memory");
    r = query("{\"a\":1}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "2,1");
    cr_assert_eq(r.stats.docs_examined, 2);
}

Test(index, definitions_persist_and_indexes_are_rebuilt)
{
    NsError err;
    cr_assert_eq(create_index("{\"email\":1}", NULL, true, false, &err), NOSQLITE_OK);
    cr_assert_eq(create_index("{\"n\":-1}", "por_n", false, true, &err), NOSQLITE_OK);
    insert_ok("{\"_id\":1,\"email\":\"a\",\"n\":1}");
    insert_ok("{\"_id\":2,\"email\":\"b\",\"n\":2}");
    db_close(db);
    cr_assert_eq(db_open(TEST_DB, &db), NOSQLITE_OK);
    c = db_get_collection(db, "c");
    cr_assert_eq(collection_index_count(c), 2);
    const IndexSpec *s = sindex_spec(collection_find_index(c, "email_1"));
    cr_assert(s->unique);
    cr_assert(sindex_spec(collection_find_index(c, "por_n"))->sparse);
    cr_assert_eq(sindex_entry_count(collection_find_index(c, "email_1")), 2);
    Result r = query("{\"email\":\"b\"}", NULL, 0, NULL);
    cr_assert_str_eq(r.ids, "2");
    cr_assert_eq(r.stats.docs_examined, 1);
    cr_assert_eq(insert("{\"_id\":3,\"email\":\"a\"}", &err), NOSQLITE_ERR_DUPLICATE_KEY);
}

/* Task 10 demo: with 100 000 documents an indexed lookup examines one
 * document; without the index it examines all of them. */
Test(index, hundred_thousand_documents, .timeout = 600)
{
    char json[128];
    for (int i = 0; i < 100000; i++) {
        snprintf(json, sizeof(json), "{\"_id\":%d,\"codigo\":\"c%06d\",\"n\":%d}", i, i, i % 97);
        BsonDoc d = parse(json);
        cr_assert_eq(collection_insert(c, d.data, d.len, NULL, NULL), NOSQLITE_OK);
        bson_doc_free(&d);
    }
    Result without = query("{\"codigo\":\"c054321\"}", NULL, 0, NULL);
    cr_assert_str_eq(without.ids, "54321");
    cr_assert_eq(without.stats.docs_examined, 100000);
    NsError err;
    cr_assert_eq(create_index("{\"codigo\":1}", NULL, true, false, &err), NOSQLITE_OK);
    Result with = query("{\"codigo\":\"c054321\"}", NULL, 0, NULL);
    cr_assert_str_eq(with.ids, "54321");
    cr_assert_eq(with.stats.docs_examined, 1);
    printf("100k documents: %llu examined without the index, %llu with it\n",
           (unsigned long long)without.stats.docs_examined, (unsigned long long)with.stats.docs_examined);
}
