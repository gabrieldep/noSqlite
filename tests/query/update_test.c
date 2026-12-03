#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api/database.h"
#include "bson/json.h"
#include "query/query.h"
#include "query/update.h"

static BsonDoc parse(const char *json)
{
    BsonDoc d = {0};
    JsonError err;
    cr_assert_eq(json_to_bson(json, strlen(json), &d, &err), NOSQLITE_OK, "%s: %s", json, err.message);
    return d;
}

/* Applies `update` to `doc` and compares the relaxed JSON result. */
static void expect_update(const char *doc, const char *update, bool inserting, const char *expected)
{
    BsonDoc d = parse(doc), s = parse(update), out = {0};
    Update *u = NULL;
    NsError err;
    ns_error_clear(&err);
    cr_assert_eq(update_compile(s.data, s.len, &u, &err), NOSQLITE_OK, "%s: %s", update, err.msg);
    cr_assert_eq(update_apply(u, d.data, d.len, inserting, &out, &err), NOSQLITE_OK, "%s: %s", update, err.msg);
    char *text = bson_to_json_string(out.data, out.len, JSON_RELAXED);
    cr_assert_str_eq(text, expected, "%s on %s", update, doc);
    free(text);
    bson_doc_free(&out);
    update_free(u);
    bson_doc_free(&d);
    bson_doc_free(&s);
}

static void expect_failure(const char *doc, const char *update, int code, const char *fragment)
{
    BsonDoc d = parse(doc), s = parse(update), out = {0};
    Update *u = NULL;
    NsError err;
    ns_error_clear(&err);
    int rc = update_compile(s.data, s.len, &u, &err);
    if (rc == NOSQLITE_OK) {
        rc = update_apply(u, d.data, d.len, false, &out, &err);
    }
    cr_assert_neq(rc, NOSQLITE_OK, "%s on %s should fail", update, doc);
    cr_assert_eq(err.code, code, "%s: code %d (%s)", update, err.code, err.msg);
    cr_assert_not_null(strstr(err.msg, fragment), "%s: %s", update, err.msg);
    bson_doc_free(&out);
    update_free(u);
    bson_doc_free(&d);
    bson_doc_free(&s);
}

Test(update, set_and_unset)
{
    expect_update("{\"_id\":1,\"a\":1}", "{\"$set\":{\"a\":2,\"b\":\"x\"}}", false, "{\"_id\":1,\"a\":2,\"b\":\"x\"}");
    expect_update("{\"_id\":1}", "{\"$set\":{\"a.b.c\":1}}", false, "{\"_id\":1,\"a\":{\"b\":{\"c\":1}}}");
    expect_update("{\"_id\":1,\"a\":{\"x\":0}}", "{\"$set\":{\"a.y\":[1,{\"z\":2}]}}", false,
                  "{\"_id\":1,\"a\":{\"x\":0,\"y\":[1,{\"z\":2}]}}");
    expect_update("{\"_id\":1,\"a\":[1,2,3]}", "{\"$set\":{\"a.1\":9}}", false, "{\"_id\":1,\"a\":[1,9,3]}");
    expect_update("{\"_id\":1,\"a\":[1]}", "{\"$set\":{\"a.3\":9}}", false, "{\"_id\":1,\"a\":[1,null,null,9]}");
    expect_update("{\"_id\":1,\"a\":[{\"b\":1}]}", "{\"$set\":{\"a.0.b\":2}}", false, "{\"_id\":1,\"a\":[{\"b\":2}]}");
    expect_update("{\"_id\":1,\"a\":1,\"b\":2}", "{\"$unset\":{\"a\":\"\",\"zz\":1}}", false, "{\"_id\":1,\"b\":2}");
    expect_update("{\"_id\":1,\"a\":{\"b\":1,\"c\":2}}", "{\"$unset\":{\"a.b\":1}}", false, "{\"_id\":1,\"a\":{\"c\":2}}");
    expect_update("{\"_id\":1,\"a\":[1,2]}", "{\"$unset\":{\"a.0\":1}}", false, "{\"_id\":1,\"a\":[null,2]}");
    expect_update("{\"_id\":1,\"a\":1}", "{\"$set\":{}}", false, "{\"_id\":1,\"a\":1}");
}

Test(update, numeric_operators)
{
    expect_update("{\"_id\":1,\"n\":1}", "{\"$inc\":{\"n\":2}}", false, "{\"_id\":1,\"n\":3}");
    expect_update("{\"_id\":1}", "{\"$inc\":{\"n\":-2}}", false, "{\"_id\":1,\"n\":-2}");
    expect_update("{\"_id\":1,\"n\":1}", "{\"$inc\":{\"n\":0.5}}", false, "{\"_id\":1,\"n\":1.5}");
    expect_update("{\"_id\":1,\"n\":2147483647}", "{\"$inc\":{\"n\":1}}", false, "{\"_id\":1,\"n\":2147483648}");
    expect_update("{\"_id\":1,\"n\":3}", "{\"$mul\":{\"n\":4}}", false, "{\"_id\":1,\"n\":12}");
    expect_update("{\"_id\":1}", "{\"$mul\":{\"n\":4}}", false, "{\"_id\":1,\"n\":0}");
    expect_update("{\"_id\":1}", "{\"$mul\":{\"n\":1.5}}", false, "{\"_id\":1,\"n\":0.0}");
    expect_update("{\"_id\":1,\"n\":5}", "{\"$min\":{\"n\":3}}", false, "{\"_id\":1,\"n\":3}");
    expect_update("{\"_id\":1,\"n\":5}", "{\"$min\":{\"n\":8}}", false, "{\"_id\":1,\"n\":5}");
    expect_update("{\"_id\":1,\"n\":5}", "{\"$max\":{\"n\":8,\"m\":1}}", false, "{\"_id\":1,\"n\":8,\"m\":1}");
    expect_update("{\"_id\":1,\"d\":{\"$date\":\"2020-01-01T00:00:00Z\"}}",
                  "{\"$max\":{\"d\":{\"$date\":\"2021-01-01T00:00:00Z\"}}}", false,
                  "{\"_id\":1,\"d\":{\"$date\":\"2021-01-01T00:00:00Z\"}}");
}

Test(update, rename_current_date_and_set_on_insert)
{
    expect_update("{\"_id\":1,\"a\":1,\"b\":2}", "{\"$rename\":{\"a\":\"c\"}}", false, "{\"_id\":1,\"b\":2,\"c\":1}");
    expect_update("{\"_id\":1,\"a\":{\"x\":1}}", "{\"$rename\":{\"a.x\":\"b.y\"}}", false,
                  "{\"_id\":1,\"a\":{},\"b\":{\"y\":1}}");
    expect_update("{\"_id\":1,\"b\":2}", "{\"$rename\":{\"a\":\"c\"}}", false, "{\"_id\":1,\"b\":2}");
    expect_update("{\"_id\":1,\"a\":1,\"b\":2}", "{\"$rename\":{\"a\":\"b\"}}", false, "{\"_id\":1,\"b\":1}");
    expect_update("{\"_id\":1,\"a\":1}", "{\"$setOnInsert\":{\"b\":2}}", false, "{\"_id\":1,\"a\":1}");
    expect_update("{\"_id\":1,\"a\":1}", "{\"$setOnInsert\":{\"b\":2}}", true, "{\"_id\":1,\"a\":1,\"b\":2}");

    BsonDoc d = parse("{\"_id\":1}");
    BsonDoc s = parse("{\"$currentDate\":{\"d\":true,\"t\":{\"$type\":\"timestamp\"}}}");
    Update *u = NULL;
    cr_assert_eq(update_compile(s.data, s.len, &u, NULL), NOSQLITE_OK);
    BsonDoc out = {0};
    cr_assert_eq(update_apply(u, d.data, d.len, false, &out, NULL), NOSQLITE_OK);
    BsonValue v;
    cr_assert(bson_find(out.data, out.len, "d", &v));
    cr_assert_eq(v.type, BSON_TYPE_DATETIME);
    cr_assert_gt(v.v.datetime, 1600000000000LL);
    cr_assert(bson_find(out.data, out.len, "t", &v));
    cr_assert_eq(v.type, BSON_TYPE_TIMESTAMP);
    bson_doc_free(&out);
    update_free(u);
    bson_doc_free(&d);
    bson_doc_free(&s);
}

Test(update, array_operators)
{
    expect_update("{\"_id\":1,\"a\":[1]}", "{\"$push\":{\"a\":2}}", false, "{\"_id\":1,\"a\":[1,2]}");
    expect_update("{\"_id\":1}", "{\"$push\":{\"a\":{\"x\":1}}}", false, "{\"_id\":1,\"a\":[{\"x\":1}]}");
    expect_update("{\"_id\":1,\"a\":[1,2]}", "{\"$push\":{\"a\":{\"$each\":[8,9],\"$position\":1}}}", false,
                  "{\"_id\":1,\"a\":[1,8,9,2]}");
    expect_update("{\"_id\":1,\"a\":[1,2,3]}", "{\"$push\":{\"a\":{\"$each\":[4],\"$slice\":-2}}}", false,
                  "{\"_id\":1,\"a\":[3,4]}");
    expect_update("{\"_id\":1,\"a\":[3,1]}", "{\"$push\":{\"a\":{\"$each\":[2],\"$sort\":1}}}", false,
                  "{\"_id\":1,\"a\":[1,2,3]}");
    expect_update("{\"_id\":1,\"a\":[{\"n\":\"b\",\"s\":2},{\"n\":\"a\",\"s\":9}]}",
                  "{\"$push\":{\"a\":{\"$each\":[{\"n\":\"c\",\"s\":5}],\"$sort\":{\"s\":-1},\"$slice\":2}}}", false,
                  "{\"_id\":1,\"a\":[{\"n\":\"a\",\"s\":9},{\"n\":\"c\",\"s\":5}]}");
    expect_update("{\"_id\":1,\"a\":[1,2]}", "{\"$addToSet\":{\"a\":2}}", false, "{\"_id\":1,\"a\":[1,2]}");
    expect_update("{\"_id\":1,\"a\":[1,2]}", "{\"$addToSet\":{\"a\":{\"$each\":[2,3,3]}}}", false,
                  "{\"_id\":1,\"a\":[1,2,3]}");
    expect_update("{\"_id\":1,\"a\":[{\"x\":1}]}", "{\"$addToSet\":{\"a\":{\"x\":1}}}", false,
                  "{\"_id\":1,\"a\":[{\"x\":1}]}");
    expect_update("{\"_id\":1,\"a\":[1,2,1,3]}", "{\"$pull\":{\"a\":1}}", false, "{\"_id\":1,\"a\":[2,3]}");
    expect_update("{\"_id\":1,\"a\":[1,5,7,2]}", "{\"$pull\":{\"a\":{\"$gte\":5}}}", false, "{\"_id\":1,\"a\":[1,2]}");
    expect_update("{\"_id\":1,\"a\":[{\"k\":1,\"v\":1},{\"k\":2}]}", "{\"$pull\":{\"a\":{\"k\":1}}}", false,
                  "{\"_id\":1,\"a\":[{\"k\":2}]}");
    expect_update("{\"_id\":1,\"a\":[\"ana\",\"bob\"]}", "{\"$pull\":{\"a\":{\"$regex\":\"^a\"}}}", false,
                  "{\"_id\":1,\"a\":[\"bob\"]}");
    expect_update("{\"_id\":1,\"a\":[1,2,3,2]}", "{\"$pullAll\":{\"a\":[2,3]}}", false, "{\"_id\":1,\"a\":[1]}");
    expect_update("{\"_id\":1,\"a\":[1,2,3]}", "{\"$pop\":{\"a\":1}}", false, "{\"_id\":1,\"a\":[1,2]}");
    expect_update("{\"_id\":1,\"a\":[1,2,3]}", "{\"$pop\":{\"a\":-1}}", false, "{\"_id\":1,\"a\":[2,3]}");
    expect_update("{\"_id\":1}", "{\"$pop\":{\"a\":1},\"$pull\":{\"b\":1}}", false, "{\"_id\":1}");
}

Test(update, replacement_documents)
{
    expect_update("{\"_id\":1,\"a\":1,\"b\":2}", "{\"c\":3}", false, "{\"_id\":1,\"c\":3}");
    expect_update("{\"_id\":1,\"a\":1}", "{\"_id\":1,\"c\":3}", false, "{\"_id\":1,\"c\":3}");
    expect_update("{\"_id\":1,\"a\":1}", "{}", false, "{\"_id\":1}");
    expect_failure("{\"_id\":1}", "{\"_id\":2,\"c\":3}", MONGO_IMMUTABLE_FIELD, "_id");
    expect_failure("{\"_id\":1}", "{\"a\":1,\"$set\":{\"b\":1}}", MONGO_DOLLAR_PREFIXED_FIELD_NAME, "$set");
}

Test(update, errors)
{
    expect_failure("{\"_id\":1}", "{\"$set\":{\"_id\":2}}", MONGO_IMMUTABLE_FIELD, "immutable field '_id'");
    expect_update("{\"_id\":1,\"a\":0}", "{\"$set\":{\"_id\":1,\"a\":1}}", false, "{\"_id\":1,\"a\":1}");
    expect_failure("{\"_id\":1}", "{\"$unset\":{\"_id\":1}}", MONGO_IMMUTABLE_FIELD, "_id");
    expect_failure("{\"_id\":1}", "{\"$set\":{\"a\":1},\"$inc\":{\"a\":1}}", MONGO_CONFLICTING_UPDATE_OPERATORS,
                   "would create a conflict at 'a'");
    expect_failure("{\"_id\":1}", "{\"$set\":{\"a\":1,\"a.b\":2}}", MONGO_CONFLICTING_UPDATE_OPERATORS, "conflict");
    expect_failure("{\"_id\":1}", "{\"$foo\":{\"a\":1}}", MONGO_FAILED_TO_PARSE, "Unknown modifier: $foo");
    expect_failure("{\"_id\":1}", "{\"$set\":5}", MONGO_FAILED_TO_PARSE, "Modifiers operate on fields");
    expect_failure("{\"_id\":1,\"a\":\"x\"}", "{\"$inc\":{\"a\":1}}", MONGO_TYPE_MISMATCH, "non-numeric type string");
    expect_failure("{\"_id\":1}", "{\"$inc\":{\"a\":\"x\"}}", MONGO_TYPE_MISMATCH, "non-numeric argument");
    expect_failure("{\"_id\":1,\"a\":1}", "{\"$push\":{\"a\":2}}", MONGO_BAD_VALUE, "must be an array");
    expect_failure("{\"_id\":1,\"a\":1}", "{\"$set\":{\"a.b\":2}}", MONGO_PATH_NOT_VIABLE, "Cannot create field 'b'");
    expect_failure("{\"_id\":1}", "{\"$set\":{\"a.$.b\":2}}", MONGO_BAD_VALUE, "positional");
    expect_failure("{\"_id\":1}", "{\"$pop\":{\"a\":2}}", MONGO_FAILED_TO_PARSE, "$pop expects 1 or -1");
    expect_failure("{\"_id\":1}", "{\"$rename\":{\"a\":\"a.b\"}}", MONGO_BAD_VALUE, "same path");
    expect_failure("{\"_id\":1}", "{\"$set\":{\"\":1}}", MONGO_EMPTY_FIELD_NAME, "empty");
}

/* ---- collection level ------------------------------------------------------------ */

static const char *TEST_DB = "test_update.nosqlite";

static Collection *fresh(Database **db)
{
    remove(TEST_DB);
    cr_assert_eq(db_open(TEST_DB, db), NOSQLITE_OK);
    Collection *c = NULL;
    cr_assert_eq(db_create_collection(*db, "c", &c, NULL), NOSQLITE_OK);
    return c;
}

static void insert(Collection *c, const char *json)
{
    BsonDoc d = parse(json);
    cr_assert_eq(collection_insert(c, d.data, d.len, NULL, NULL), NOSQLITE_OK);
    bson_doc_free(&d);
}

static char *get(Collection *c, int id)
{
    BsonValue v = bson_int32(id);
    BsonDoc d = {0};
    if (collection_find_by_id(c, &v, &d) != NOSQLITE_OK) {
        char *missing = malloc(16);
        strcpy(missing, "<missing>");
        return missing;
    }
    char *text = bson_to_json_string(d.data, d.len, JSON_RELAXED);
    bson_doc_free(&d);
    return text;
}

static void run_update(Collection *c, const char *filter, const char *update, bool multi, bool upsert,
                       UpdateResult *r)
{
    BsonDoc f = parse(filter), u = parse(update);
    NsError err;
    ns_error_clear(&err);
    cr_assert_eq(collection_update(c, f.data, f.len, u.data, u.len, multi, upsert, r, &err), NOSQLITE_OK, "%s", err.msg);
    bson_doc_free(&f);
    bson_doc_free(&u);
}

Test(update_collection, multi_matched_and_modified)
{
    Database *db;
    Collection *c = fresh(&db);
    insert(c, "{\"_id\":1,\"nome\":\"ana\",\"idade\":30}");
    insert(c, "{\"_id\":2,\"nome\":\"bob\",\"idade\":30}");
    insert(c, "{\"_id\":3,\"nome\":\"caio\",\"idade\":41}");

    UpdateResult r;
    run_update(c, "{\"nome\":\"ana\"}", "{\"$inc\":{\"idade\":1}}", false, false, &r);
    cr_assert_eq(r.matched, 1);
    cr_assert_eq(r.modified, 1);
    char *t = get(c, 1);
    cr_assert_str_eq(t, "{\"_id\":1,\"nome\":\"ana\",\"idade\":31}");
    free(t);

    run_update(c, "{\"idade\":{\"$gte\":30}}", "{\"$set\":{\"ativo\":true}}", true, false, &r);
    cr_assert_eq(r.matched, 3);
    cr_assert_eq(r.modified, 3);
    run_update(c, "{}", "{\"$set\":{\"ativo\":true}}", true, false, &r);
    cr_assert_eq(r.matched, 3);
    cr_assert_eq(r.modified, 0, "setting the same value modifies nothing");
    run_update(c, "{\"idade\":30}", "{\"$set\":{\"x\":1}}", false, false, &r);
    cr_assert_eq(r.matched, 1, "without multi only the first match changes");
    run_update(c, "{\"nome\":\"zz\"}", "{\"$set\":{\"x\":1}}", true, false, &r);
    cr_assert_eq(r.matched, 0);
    cr_assert_not(r.upserted);

    BsonDoc f = parse("{}"), rep = parse("{\"a\":1}");
    NsError err;
    cr_assert_neq(collection_update(c, f.data, f.len, rep.data, rep.len, true, false, &r, &err), NOSQLITE_OK);
    bson_doc_free(&f);
    bson_doc_free(&rep);
    db_close(db);
    remove(TEST_DB);
}

Test(update_collection, upserts)
{
    Database *db;
    Collection *c = fresh(&db);
    UpdateResult r;
    run_update(c, "{\"_id\":7,\"nome\":\"x\",\"idade\":{\"$gt\":5},\"$and\":[{\"cidade\":\"rio\"}]}",
               "{\"$set\":{\"ok\":true},\"$setOnInsert\":{\"criado\":1}}", false, true, &r);
    cr_assert(r.upserted);
    cr_assert_eq(r.matched, 0);
    BsonValue id;
    cr_assert(bson_find(r.upserted_id.data, r.upserted_id.len, "_id", &id));
    cr_assert_eq(id.v.i32, 7);
    update_result_free(&r);
    char *t = get(c, 7);
    cr_assert_str_eq(t, "{\"_id\":7,\"nome\":\"x\",\"cidade\":\"rio\",\"ok\":true,\"criado\":1}");
    free(t);

    /* Second run matches: $setOnInsert is not applied. */
    run_update(c, "{\"_id\":7}", "{\"$set\":{\"ok\":false},\"$setOnInsert\":{\"criado\":2}}", false, true, &r);
    cr_assert_not(r.upserted);
    cr_assert_eq(r.modified, 1);
    t = get(c, 7);
    cr_assert_str_eq(t, "{\"_id\":7,\"nome\":\"x\",\"cidade\":\"rio\",\"ok\":false,\"criado\":1}");
    free(t);

    /* Replacement upsert keeps only the query _id. */
    run_update(c, "{\"_id\":8,\"nome\":\"ignored\"}", "{\"v\":1}", false, true, &r);
    cr_assert(r.upserted);
    update_result_free(&r);
    t = get(c, 8);
    cr_assert_str_eq(t, "{\"_id\":8,\"v\":1}");
    free(t);

    /* No _id in the query: an ObjectId is generated. */
    run_update(c, "{\"nome\":\"novo\"}", "{\"$inc\":{\"n\":1}}", false, true, &r);
    cr_assert(r.upserted);
    cr_assert(bson_find(r.upserted_id.data, r.upserted_id.len, "_id", &id));
    cr_assert_eq(id.type, BSON_TYPE_OID);
    update_result_free(&r);
    cr_assert_eq(collection_count(c), 3);
    db_close(db);
    remove(TEST_DB);
}

Test(update_collection, size_changes_between_inline_and_overflow)
{
    Database *db;
    Collection *c = fresh(&db);
    insert(c, "{\"_id\":1,\"a\":1}");
    insert(c, "{\"_id\":2,\"b\":2}");
    size_t n = 100 * 1024;
    char *big = malloc(n + 64);
    memcpy(big, "{\"$set\":{\"blob\":\"", 17);
    memset(big + 17, 'x', n);
    memcpy(big + 17 + n, "\"}}", 4);
    UpdateResult r;
    run_update(c, "{\"_id\":1}", big, false, false, &r);
    free(big);
    BsonValue one = bson_int32(1);
    BsonDoc d = {0};
    cr_assert_eq(collection_find_by_id(c, &one, &d), NOSQLITE_OK);
    BsonValue blob;
    cr_assert(bson_find(d.data, d.len, "blob", &blob));
    cr_assert_eq(blob.v.str.len, n);
    bson_doc_free(&d);
    cr_assert_gt(collection_storage_size(c), n);

    run_update(c, "{\"_id\":1}", "{\"$unset\":{\"blob\":1}}", false, false, &r);
    char *t = get(c, 1);
    cr_assert_str_eq(t, "{\"_id\":1,\"a\":1}");
    free(t);
    t = get(c, 2);
    cr_assert_str_eq(t, "{\"_id\":2,\"b\":2}");
    free(t);
    cr_assert_lt(collection_storage_size(c), 3 * 4096);
    db_close(db);
    remove(TEST_DB);
}

Test(update_collection, delete_with_limits)
{
    Database *db;
    Collection *c = fresh(&db);
    for (int i = 0; i < 10; i++) {
        char json[64];
        snprintf(json, sizeof(json), "{\"_id\":%d,\"par\":%s}", i, i % 2 == 0 ? "true" : "false");
        insert(c, json);
    }
    BsonDoc f = parse("{\"par\":true}");
    int64_t deleted = 0;
    cr_assert_eq(collection_delete(c, f.data, f.len, 1, &deleted, NULL), NOSQLITE_OK);
    cr_assert_eq(deleted, 1);
    cr_assert_eq(collection_delete(c, f.data, f.len, 0, &deleted, NULL), NOSQLITE_OK);
    cr_assert_eq(deleted, 4);
    cr_assert_eq(collection_count(c), 5);
    NsError err;
    cr_assert_neq(collection_delete(c, f.data, f.len, 5, &deleted, &err), NOSQLITE_OK);
    bson_doc_free(&f);
    cr_assert_eq(collection_delete(c, NULL, 0, 0, &deleted, NULL), NOSQLITE_OK);
    cr_assert_eq(deleted, 5);
    cr_assert_eq(collection_count(c), 0);
    db_close(db);
    remove(TEST_DB);
}

Test(update_collection, find_and_modify)
{
    Database *db;
    Collection *c = fresh(&db);
    insert(c, "{\"_id\":1,\"fila\":\"a\",\"pri\":2}");
    insert(c, "{\"_id\":2,\"fila\":\"a\",\"pri\":9}");
    insert(c, "{\"_id\":3,\"fila\":\"b\",\"pri\":5}");

    BsonDoc q = parse("{\"fila\":\"a\"}"), s = parse("{\"pri\":-1}"), u = parse("{\"$set\":{\"pego\":true}}");
    BsonDoc fields = parse("{\"pri\":1}");
    FindAndModifyOptions o = {.query = q.data, .query_len = q.len, .sort = s.data, .sort_len = s.len,
                              .update = u.data, .update_len = u.len, .fields = fields.data,
                              .fields_len = fields.len, .return_new = true};
    FindAndModifyResult r;
    NsError err;
    cr_assert_eq(collection_find_and_modify(c, &o, &r, &err), NOSQLITE_OK, "%s", err.msg);
    cr_assert_eq(r.n, 1);
    cr_assert(r.updated_existing);
    char *t = bson_to_json_string(r.value.data, r.value.len, JSON_RELAXED);
    cr_assert_str_eq(t, "{\"_id\":2,\"pri\":9}");
    free(t);
    find_and_modify_result_free(&r);
    t = get(c, 2);
    cr_assert_str_eq(t, "{\"_id\":2,\"fila\":\"a\",\"pri\":9,\"pego\":true}");
    free(t);

    /* new = false returns the document before the change. */
    o.return_new = false;
    o.fields = NULL;
    o.fields_len = 0;
    BsonDoc u2 = parse("{\"$inc\":{\"pri\":1}}");
    o.update = u2.data;
    o.update_len = u2.len;
    o.sort = NULL;
    o.sort_len = 0;
    cr_assert_eq(collection_find_and_modify(c, &o, &r, &err), NOSQLITE_OK);
    t = bson_to_json_string(r.value.data, r.value.len, JSON_RELAXED);
    cr_assert_str_eq(t, "{\"_id\":1,\"fila\":\"a\",\"pri\":2}");
    free(t);
    find_and_modify_result_free(&r);

    /* remove */
    BsonDoc qb = parse("{\"fila\":\"b\"}");
    FindAndModifyOptions del = {.query = qb.data, .query_len = qb.len, .remove = true};
    cr_assert_eq(collection_find_and_modify(c, &del, &r, &err), NOSQLITE_OK);
    cr_assert_eq(r.n, 1);
    cr_assert_not_null(r.value.data);
    find_and_modify_result_free(&r);
    cr_assert_eq(collection_count(c), 2);

    /* no match, no upsert: value is null */
    cr_assert_eq(collection_find_and_modify(c, &del, &r, &err), NOSQLITE_OK);
    cr_assert_eq(r.n, 0);
    cr_assert_null(r.value.data);
    find_and_modify_result_free(&r);

    /* upsert with new = true */
    BsonDoc qz = parse("{\"fila\":\"z\"}");
    FindAndModifyOptions up = {.query = qz.data, .query_len = qz.len, .update = u.data, .update_len = u.len,
                               .upsert = true, .return_new = true};
    cr_assert_eq(collection_find_and_modify(c, &up, &r, &err), NOSQLITE_OK, "%s", err.msg);
    cr_assert(r.upserted);
    cr_assert_not_null(r.value.data);
    BsonValue v;
    cr_assert(bson_find(r.value.data, r.value.len, "pego", &v));
    find_and_modify_result_free(&r);

    FindAndModifyOptions bad = {.query = q.data, .query_len = q.len, .update = u.data, .update_len = u.len,
                                .remove = true};
    cr_assert_neq(collection_find_and_modify(c, &bad, &r, &err), NOSQLITE_OK);
    bson_doc_free(&q);
    bson_doc_free(&s);
    bson_doc_free(&u);
    bson_doc_free(&u2);
    bson_doc_free(&qb);
    bson_doc_free(&qz);
    bson_doc_free(&fields);
    db_close(db);
    remove(TEST_DB);
}
