#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api/database.h"
#include "bson/json.h"
#include "query/projection.h"
#include "query/query.h"
#include "query/sort.h"

static const char *TEST_DB = "test_find.nosqlite";
static Database *db;
static Collection *users;

static BsonDoc parse(const char *json)
{
    BsonDoc d = {0};
    JsonError err;
    cr_assert_eq(json_to_bson(json, strlen(json), &d, &err), NOSQLITE_OK, "%s: %s", json, err.message);
    return d;
}

static void insert(Collection *c, const char *json)
{
    BsonDoc d = parse(json);
    NsError err;
    cr_assert_eq(collection_insert(c, d.data, d.len, NULL, &err), NOSQLITE_OK, "%s", err.msg);
    bson_doc_free(&d);
}

static void setup(void)
{
    remove(TEST_DB);
    cr_assert_eq(db_open(TEST_DB, &db), NOSQLITE_OK);
    cr_assert_eq(db_create_collection(db, "users", &users, NULL), NOSQLITE_OK);
    insert(users, "{\"_id\":1,\"nome\":\"ana\",\"idade\":30,\"tags\":[\"a\",\"b\"],\"dono\":{\"nome\":\"x\",\"cpf\":1}}");
    insert(users, "{\"_id\":2,\"nome\":\"bob\",\"idade\":25,\"tags\":[\"b\"]}");
    insert(users, "{\"_id\":3,\"nome\":\"caio\",\"idade\":41,\"tags\":[]}");
    insert(users, "{\"_id\":4,\"nome\":\"dani\",\"idade\":25}");
    insert(users, "{\"_id\":5,\"nome\":\"eva\",\"idade\":19,\"tags\":[\"c\",\"a\"]}");
}

static void teardown(void)
{
    db_close(db);
    remove(TEST_DB);
}

/* Runs a find and returns the results as compact JSON joined by '\n'. */
static char *find(const char *filter, const char *sort, const char *proj, int64_t skip, int64_t limit)
{
    BsonDoc f = {0}, s = {0}, p = {0};
    if (filter) f = parse(filter);
    if (sort) s = parse(sort);
    if (proj) p = parse(proj);
    FindOptions o = {.filter = f.data, .filter_len = f.len, .sort = s.data, .sort_len = s.len,
                     .projection = p.data, .projection_len = p.len, .skip = skip, .limit = limit};
    FindCursor *cur = NULL;
    NsError err;
    cr_assert_eq(collection_find(users, &o, &cur, &err), NOSQLITE_OK, "find failed: %s", err.msg);
    Buf out;
    buf_init(&out);
    BsonDoc d;
    int r;
    while ((r = find_cursor_next(cur, users, &d, &err)) == 1) {
        if (out.len > 0) buf_putc(&out, '\n');
        bson_to_json(&out, d.data, d.len, JSON_RELAXED);
        bson_doc_free(&d);
    }
    cr_assert_eq(r, 0);
    find_cursor_close(cur);
    bson_doc_free(&f);
    bson_doc_free(&s);
    bson_doc_free(&p);
    buf_cstr(&out);
    return (char *)buf_detach(&out, NULL);
}

/* Only the _id values, e.g. "1,3,5". */
static char *ids(const char *filter, const char *sort, int64_t skip, int64_t limit)
{
    char *all = find(filter, sort, "{\"_id\":1}", skip, limit);
    Buf out;
    buf_init(&out);
    for (char *line = strtok(all, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        int id;
        cr_assert_eq(sscanf(line, "{\"_id\":%d}", &id), 1, "%s", line);
        if (out.len > 0) buf_putc(&out, ',');
        buf_printf(&out, "%d", id);
    }
    free(all);
    buf_cstr(&out);
    return (char *)buf_detach(&out, NULL);
}

static void expect_ids(const char *filter, const char *sort, int64_t skip, int64_t limit, const char *expected)
{
    char *got = ids(filter, sort, skip, limit);
    cr_assert_str_eq(got, expected, "filter %s sort %s skip %lld limit %lld", filter ? filter : "-",
                     sort ? sort : "-", (long long)skip, (long long)limit);
    free(got);
}

TestSuite(find, .init = setup, .fini = teardown);

Test(find, filters_skip_and_limit)
{
    expect_ids(NULL, NULL, 0, 0, "1,2,3,4,5");
    expect_ids("{\"idade\":{\"$gt\":25}}", NULL, 0, 0, "1,3");
    expect_ids("{\"tags\":\"a\"}", NULL, 0, 0, "1,5");
    expect_ids("{\"tags\":{\"$size\":0}}", NULL, 0, 0, "3");
    expect_ids("{\"dono.nome\":\"x\"}", NULL, 0, 0, "1");
    expect_ids("{\"nome\":{\"$regex\":\"^[a-c]\"}}", NULL, 0, 0, "1,2,3");
    expect_ids(NULL, NULL, 2, 0, "3,4,5");
    expect_ids(NULL, NULL, 1, 2, "2,3");
    expect_ids(NULL, NULL, 0, -2, "1,2");
    expect_ids(NULL, NULL, 10, 0, "");
    expect_ids("{\"idade\":{\"$lt\":0}}", NULL, 0, 0, "");

    BsonDoc f = parse("{\"idade\":{\"$gte\":25}}");
    FindOptions o = {.filter = f.data, .filter_len = f.len};
    FindCursor *cur = NULL;
    cr_assert_eq(collection_find(users, &o, &cur, NULL), NOSQLITE_OK);
    cr_assert_eq(find_cursor_remaining(cur), 4);
    cr_assert_eq(find_cursor_stats(cur)->docs_examined, 5);
    cr_assert_str_eq(find_cursor_stats(cur)->index_used, "");
    find_cursor_close(cur);
    bson_doc_free(&f);
}

Test(find, sort_multiple_fields_and_stability)
{
    expect_ids(NULL, "{\"idade\":1}", 0, 0, "5,2,4,1,3");
    expect_ids(NULL, "{\"idade\":-1}", 0, 0, "3,1,2,4,5"); /* 2 and 4 tie: input order kept */
    expect_ids(NULL, "{\"idade\":-1,\"nome\":-1}", 0, 0, "3,1,4,2,5");
    expect_ids(NULL, "{\"nome\":-1}", 1, 2, "4,3");
    expect_ids("{\"idade\":25}", "{\"nome\":-1}", 0, 0, "4,2");
    expect_ids(NULL, "{\"$natural\":-1}", 0, 0, "5,4,3,2,1");
    /* Arrays sort by their smallest element ascending (largest descending);
     * missing fields sort as null and [] even lower. */
    expect_ids(NULL, "{\"tags\":1}", 0, 0, "3,4,1,5,2");
    expect_ids(NULL, "{\"tags\":-1}", 0, 0, "5,1,2,4,3");
}

Test(find, sort_of_mixed_types_uses_bson_order)
{
    Collection *mixed = NULL;
    db_create_collection(db, "mixed", &mixed, NULL);
    insert(mixed, "{\"_id\":1,\"v\":\"text\"}");
    insert(mixed, "{\"_id\":2,\"v\":5}");
    insert(mixed, "{\"_id\":3,\"v\":null}");
    insert(mixed, "{\"_id\":4,\"v\":{\"a\":1}}");
    insert(mixed, "{\"_id\":5,\"v\":true}");
    insert(mixed, "{\"_id\":6,\"v\":1.5}");
    insert(mixed, "{\"_id\":7}");
    BsonDoc s = parse("{\"v\":1}");
    FindOptions o = {.sort = s.data, .sort_len = s.len};
    FindCursor *cur = NULL;
    cr_assert_eq(collection_find(mixed, &o, &cur, NULL), NOSQLITE_OK);
    int order[7], n = 0;
    BsonDoc d;
    while (find_cursor_next(cur, mixed, &d, NULL) == 1) {
        BsonValue id;
        bson_find(d.data, d.len, "_id", &id);
        order[n++] = id.v.i32;
        bson_doc_free(&d);
    }
    find_cursor_close(cur);
    bson_doc_free(&s);
    int expected[] = {3, 7, 6, 2, 1, 4, 5}; /* null, missing, numbers, string, object, bool */
    cr_assert_eq(n, 7);
    for (int i = 0; i < 7; i++) {
        cr_assert_eq(order[i], expected[i], "position %d", i);
    }
}

Test(find, projections)
{
    char *out = find("{\"_id\":1}", NULL, "{\"nome\":1}", 0, 0);
    cr_assert_str_eq(out, "{\"_id\":1,\"nome\":\"ana\"}");
    free(out);
    out = find("{\"_id\":1}", NULL, "{\"nome\":1,\"_id\":0}", 0, 0);
    cr_assert_str_eq(out, "{\"nome\":\"ana\"}");
    free(out);
    out = find("{\"_id\":1}", NULL, "{\"dono.cpf\":0,\"tags\":0}", 0, 0);
    cr_assert_str_eq(out, "{\"_id\":1,\"nome\":\"ana\",\"idade\":30,\"dono\":{\"nome\":\"x\"}}");
    free(out);
    out = find("{\"_id\":1}", NULL, "{\"dono.nome\":1}", 0, 0);
    cr_assert_str_eq(out, "{\"_id\":1,\"dono\":{\"nome\":\"x\"}}");
    free(out);
    out = find("{\"_id\":1}", NULL, "{\"dono\":{\"nome\":1}}", 0, 0);
    cr_assert_str_eq(out, "{\"_id\":1,\"dono\":{\"nome\":\"x\"}}");
    free(out);
    out = find("{\"_id\":1}", NULL, "{\"_id\":0}", 0, 0);
    cr_assert_str_eq(out, "{\"nome\":\"ana\",\"idade\":30,\"tags\":[\"a\",\"b\"],\"dono\":{\"nome\":\"x\",\"cpf\":1}}");
    free(out);
    out = find("{\"_id\":2}", NULL, "{\"idadeMais1\":{\"$add\":[\"$idade\",1]},\"nome\":1}", 0, 0);
    cr_assert_str_eq(out, "{\"_id\":2,\"nome\":\"bob\",\"idadeMais1\":26}");
    free(out);
    /* Sort + projection together, as in the CLI demo. */
    out = find(NULL, "{\"idade\":-1}", "{\"nome\":1}", 0, 2);
    cr_assert_str_eq(out, "{\"_id\":3,\"nome\":\"caio\"}\n{\"_id\":1,\"nome\":\"ana\"}");
    free(out);
}

Test(find, projection_through_arrays_of_documents)
{
    Collection *orders = NULL;
    db_create_collection(db, "orders", &orders, NULL);
    insert(orders, "{\"_id\":1,\"itens\":[{\"sku\":\"a\",\"preco\":5},{\"sku\":\"b\",\"preco\":7},3]}");
    const char *json = "{\"_id\":1,\"itens\":[{\"sku\":\"a\",\"preco\":5},{\"sku\":\"b\",\"preco\":7},3]}";
    BsonDoc doc = parse(json);

    struct {
        const char *spec;
        const char *expected;
    } cases[] = {
        {"{\"itens.preco\":1}", "{\"_id\":1,\"itens\":[{\"preco\":5},{\"preco\":7}]}"},
        {"{\"itens.preco\":0}", "{\"_id\":1,\"itens\":[{\"sku\":\"a\"},{\"sku\":\"b\"},3]}"},
    };
    for (size_t i = 0; i < 2; i++) {
        BsonDoc spec = parse(cases[i].spec);
        Projection *p = NULL;
        cr_assert_eq(projection_compile(spec.data, spec.len, PROJ_FIND, &p, NULL), NOSQLITE_OK);
        BsonDoc out = {0};
        cr_assert_eq(projection_apply(p, doc.data, doc.len, &out, NULL), NOSQLITE_OK);
        char *text = bson_to_json_string(out.data, out.len, JSON_RELAXED);
        cr_assert_str_eq(text, cases[i].expected, "%s", cases[i].spec);
        free(text);
        bson_doc_free(&out);
        projection_free(p);
        bson_doc_free(&spec);
    }
    bson_doc_free(&doc);
}

static void projection_error(const char *spec, int code, const char *fragment)
{
    BsonDoc s = parse(spec);
    Projection *p = NULL;
    NsError err;
    ns_error_clear(&err);
    cr_assert_neq(projection_compile(s.data, s.len, PROJ_FIND, &p, &err), NOSQLITE_OK, "%s", spec);
    cr_assert_eq(err.code, code, "%s: %d %s", spec, err.code, err.msg);
    cr_assert_not_null(strstr(err.msg, fragment), "%s: %s", spec, err.msg);
    bson_doc_free(&s);
}

Test(find, invalid_projections_and_sorts)
{
    projection_error("{\"a\":1,\"b\":0}", 31254, "Cannot do exclusion on field b in inclusion projection");
    projection_error("{\"a\":0,\"b\":{\"$add\":[1,2]}}", 31252, "exclusion projection");
    projection_error("{\"a\":1,\"a.b\":1}", 31249, "Path collision");
    projection_error("{\"a\":{}}", 51270, "empty sub-projection");
    projection_error("{\"a\":{\"$slice\":2}}", MONGO_NOT_IMPLEMENTED, "$slice");

    SortSpec s;
    NsError err;
    BsonDoc bad = parse("{\"a\":2}");
    cr_assert_neq(sort_spec_parse(bad.data, bad.len, &s, &err), NOSQLITE_OK);
    cr_assert_eq(err.code, 15975);
    bson_doc_free(&bad);
}

Test(find, count_and_distinct)
{
    int64_t n = 0;
    BsonDoc f = parse("{\"idade\":25}");
    cr_assert_eq(collection_count_matching(users, f.data, f.len, 0, 0, &n, NULL), NOSQLITE_OK);
    cr_assert_eq(n, 2);
    cr_assert_eq(collection_count_matching(users, NULL, 0, 1, 2, &n, NULL), NOSQLITE_OK);
    cr_assert_eq(n, 2);
    cr_assert_eq(collection_count_matching(users, NULL, 0, 4, 0, &n, NULL), NOSQLITE_OK);
    cr_assert_eq(n, 1);
    bson_doc_free(&f);

    BsonDoc values = {0};
    cr_assert_eq(collection_distinct(users, "tags", NULL, 0, &values, NULL), NOSQLITE_OK);
    Buf out;
    buf_init(&out);
    bson_array_to_json(&out, values.data, values.len, JSON_RELAXED);
    cr_assert_str_eq(buf_cstr(&out), "[\"a\",\"b\",\"c\"]");
    bson_doc_free(&values);
    buf_clear(&out);
    f = parse("{\"idade\":{\"$lt\":40}}");
    cr_assert_eq(collection_distinct(users, "idade", f.data, f.len, &values, NULL), NOSQLITE_OK);
    bson_array_to_json(&out, values.data, values.len, JSON_RELAXED);
    cr_assert_str_eq(buf_cstr(&out), "[30,25,19]");
    bson_doc_free(&values);
    bson_doc_free(&f);
    buf_free(&out);
}
