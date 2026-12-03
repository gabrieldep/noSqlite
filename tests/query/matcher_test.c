#include <criterion/criterion.h>
#include <string.h>

#include "bson/json.h"
#include "errors/storage_error.h"
#include "query/matcher.h"

static BsonDoc parse(const char *json)
{
    BsonDoc d = {0};
    JsonError err;
    cr_assert_eq(json_to_bson(json, strlen(json), &d, &err), NOSQLITE_OK, "%s: %s", json, err.message);
    return d;
}

typedef struct Case {
    const char *filter;
    const char *doc;
    bool expected;
} Case;

static void run_cases(const Case *cases, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        BsonDoc f = parse(cases[i].filter);
        BsonDoc d = parse(cases[i].doc);
        Matcher *m = NULL;
        NsError err;
        cr_assert_eq(matcher_compile(f.data, f.len, &m, &err), NOSQLITE_OK, "%s: %s", cases[i].filter, err.msg);
        cr_assert_eq(matcher_matches(m, d.data, d.len), cases[i].expected, "filter %s on %s should be %s",
                     cases[i].filter, cases[i].doc, cases[i].expected ? "true" : "false");
        matcher_free(m);
        bson_doc_free(&f);
        bson_doc_free(&d);
    }
}

#define RUN(cases) run_cases(cases, sizeof(cases) / sizeof(cases[0]))

Test(matcher, equality_and_paths)
{
    static const Case cases[] = {
        {"{}", "{\"a\":1}", true},
        {"{\"a\":1}", "{\"a\":1}", true},
        {"{\"a\":1}", "{\"a\":1.0}", true},
        {"{\"a\":1}", "{\"a\":{\"$numberLong\":\"1\"}}", true},
        {"{\"a\":1}", "{\"a\":\"1\"}", false},
        {"{\"a\":1}", "{\"a\":[0,1]}", true},
        {"{\"a\":1,\"b\":2}", "{\"a\":1,\"b\":3}", false},
        {"{\"a\":[1,2]}", "{\"a\":[1,2]}", true},
        {"{\"a\":[1,2]}", "{\"a\":[[1,2],3]}", true},
        {"{\"a\":[1,2]}", "{\"a\":[2,1]}", false},
        {"{\"a\":null}", "{}", true},
        {"{\"a\":null}", "{\"a\":null}", true},
        {"{\"a\":null}", "{\"a\":0}", false},
        {"{\"a\":null}", "{\"a\":[1,null]}", true},
        {"{\"a\":null}", "{\"a\":[]}", false},
        {"{\"a\":{}}", "{\"a\":{}}", true},
        {"{\"a\":{\"b\":1}}", "{\"a\":{\"b\":1}}", true},
        {"{\"a\":{\"b\":1}}", "{\"a\":{\"b\":1,\"c\":2}}", false},
        {"{\"a.b\":1}", "{\"a\":{\"b\":1}}", true},
        {"{\"a.b\":1}", "{\"a\":[{\"b\":0},{\"b\":1}]}", true},
        {"{\"a.b\":1}", "{\"a\":[{\"b\":[0,1]}]}", true},
        {"{\"a.b\":1}", "{\"a\":5}", false},
        {"{\"a.b\":null}", "{\"a\":[{\"b\":0},{\"c\":1}]}", true},
        {"{\"a.b\":null}", "{\"a\":[1,2]}", true},
        {"{\"a.0\":5}", "{\"a\":[5,6]}", true},
        {"{\"a.1\":5}", "{\"a\":[5,6]}", false},
        {"{\"a.0.b\":1}", "{\"a\":[{\"b\":1}]}", true},
        {"{\"a.b.c\":\"x\"}", "{\"a\":{\"b\":[{\"c\":\"y\"},{\"c\":\"x\"}]}}", true},
        {"{\"_id\":{\"$oid\":\"507f1f77bcf86cd799439011\"}}", "{\"_id\":{\"$oid\":\"507f1f77bcf86cd799439011\"}}", true},
        {"{\"a\":{\"$eq\":{\"b\":1}}}", "{\"a\":{\"b\":1}}", true},
        {"{\"$comment\":\"why\",\"a\":1}", "{\"a\":1}", true},
    };
    RUN(cases);
}

Test(matcher, comparisons_bracket_types)
{
    static const Case cases[] = {
        {"{\"a\":{\"$gt\":5}}", "{\"a\":6}", true},
        {"{\"a\":{\"$gt\":5}}", "{\"a\":5}", false},
        {"{\"a\":{\"$gte\":5}}", "{\"a\":5.0}", true},
        {"{\"a\":{\"$gt\":5}}", "{\"a\":\"6\"}", false},
        {"{\"a\":{\"$lt\":5}}", "{\"a\":\"1\"}", false},
        {"{\"a\":{\"$gt\":5}}", "{\"a\":[1,7]}", true},
        {"{\"a\":{\"$gt\":5}}", "{}", false},
        {"{\"a\":{\"$lt\":5}}", "{}", false},
        {"{\"a\":{\"$gte\":null}}", "{}", true},
        {"{\"a\":{\"$gt\":null}}", "{\"a\":null}", false},
        {"{\"a\":{\"$lt\":\"b\"}}", "{\"a\":\"a\"}", true},
        {"{\"a\":{\"$gt\":5,\"$lt\":10}}", "{\"a\":7}", true},
        {"{\"a\":{\"$gt\":5,\"$lt\":10}}", "{\"a\":[4,11]}", true},
        {"{\"a\":{\"$lte\":2.5}}", "{\"a\":{\"$numberLong\":\"2\"}}", true},
        {"{\"a\":{\"$gt\":{\"$date\":\"2020-01-01T00:00:00Z\"}}}", "{\"a\":{\"$date\":\"2021-01-01T00:00:00Z\"}}", true},
        {"{\"a\":{\"$gt\":{\"$date\":\"2020-01-01T00:00:00Z\"}}}", "{\"a\":5}", false},
        {"{\"a\":{\"$lt\":{\"$maxKey\":1}}}", "{\"a\":\"x\"}", true},
        {"{\"a\":{\"$gt\":{\"$minKey\":1}}}", "{\"a\":{\"$minKey\":1}}", false},
        {"{\"a\":{\"$ne\":1}}", "{\"a\":2}", true},
        {"{\"a\":{\"$ne\":1}}", "{\"a\":[1,2]}", false},
        {"{\"a\":{\"$ne\":1}}", "{}", true},
        {"{\"a\":{\"$ne\":null}}", "{}", false},
        {"{\"a\":{\"$ne\":null}}", "{\"a\":0}", true},
    };
    RUN(cases);
}

Test(matcher, sets_elements_and_arrays)
{
    static const Case cases[] = {
        {"{\"a\":{\"$in\":[1,2]}}", "{\"a\":2}", true},
        {"{\"a\":{\"$in\":[1,2]}}", "{\"a\":[5,2]}", true},
        {"{\"a\":{\"$in\":[1,2]}}", "{\"a\":3}", false},
        {"{\"a\":{\"$in\":[1,null]}}", "{}", true},
        {"{\"a\":{\"$in\":[]}}", "{\"a\":1}", false},
        {"{\"a\":{\"$in\":[{\"$regularExpression\":{\"pattern\":\"^x\",\"options\":\"\"}}]}}", "{\"a\":\"xy\"}", true},
        {"{\"a\":{\"$nin\":[1,2]}}", "{\"a\":3}", true},
        {"{\"a\":{\"$nin\":[1,2]}}", "{\"a\":[3,1]}", false},
        {"{\"a\":{\"$nin\":[1,2]}}", "{}", true},
        {"{\"a\":{\"$exists\":true}}", "{\"a\":null}", true},
        {"{\"a\":{\"$exists\":true}}", "{}", false},
        {"{\"a\":{\"$exists\":false}}", "{}", true},
        {"{\"a\":{\"$exists\":0}}", "{\"a\":1}", false},
        {"{\"a.b\":{\"$exists\":true}}", "{\"a\":[1,2]}", false},
        {"{\"a.b\":{\"$exists\":true}}", "{\"a\":[1,{\"b\":null}]}", true},
        {"{\"a\":{\"$type\":\"string\"}}", "{\"a\":\"x\"}", true},
        {"{\"a\":{\"$type\":\"string\"}}", "{\"a\":1}", false},
        {"{\"a\":{\"$type\":\"number\"}}", "{\"a\":1.5}", true},
        {"{\"a\":{\"$type\":\"number\"}}", "{\"a\":{\"$numberDecimal\":\"1\"}}", true},
        {"{\"a\":{\"$type\":\"array\"}}", "{\"a\":[1]}", true},
        {"{\"a\":{\"$type\":\"int\"}}", "{\"a\":[1]}", true},
        {"{\"a\":{\"$type\":[2,\"bool\"]}}", "{\"a\":true}", true},
        {"{\"a\":{\"$type\":10}}", "{\"a\":null}", true},
        {"{\"a\":{\"$type\":\"null\"}}", "{}", false},
        {"{\"a\":{\"$size\":2}}", "{\"a\":[1,2]}", true},
        {"{\"a\":{\"$size\":2}}", "{\"a\":[[1,2]]}", false},
        {"{\"a\":{\"$size\":0}}", "{\"a\":[]}", true},
        {"{\"a\":{\"$size\":1}}", "{\"a\":1}", false},
        {"{\"a\":{\"$all\":[1,2]}}", "{\"a\":[2,3,1]}", true},
        {"{\"a\":{\"$all\":[1,2]}}", "{\"a\":[1]}", false},
        {"{\"a\":{\"$all\":[1]}}", "{\"a\":1}", true},
        {"{\"a\":{\"$all\":[]}}", "{\"a\":[1]}", false},
        {"{\"a\":{\"$all\":[{\"$elemMatch\":{\"b\":1}},{\"$elemMatch\":{\"c\":2}}]}}", "{\"a\":[{\"b\":1},{\"c\":2}]}", true},
        {"{\"a\":{\"$elemMatch\":{\"$gt\":5,\"$lt\":10}}}", "{\"a\":[4,11]}", false},
        {"{\"a\":{\"$elemMatch\":{\"$gt\":5,\"$lt\":10}}}", "{\"a\":[4,7]}", true},
        {"{\"a\":{\"$elemMatch\":{\"b\":1,\"c\":2}}}", "{\"a\":[{\"b\":1},{\"c\":2}]}", false},
        {"{\"a\":{\"$elemMatch\":{\"b\":1,\"c\":2}}}", "{\"a\":[{\"b\":1,\"c\":2}]}", true},
        {"{\"a\":{\"$elemMatch\":{\"b\":{\"$gte\":2}}}}", "{\"a\":[{\"b\":1},{\"b\":3}]}", true},
        {"{\"a\":{\"$elemMatch\":{\"b\":1}}}", "{\"a\":{\"b\":1}}", false},
        {"{\"a\":{\"$elemMatch\":{\"$or\":[{\"b\":1},{\"b\":2}]}}}", "{\"a\":[{\"b\":2}]}", true},
        {"{\"a\":{\"$mod\":[3,1]}}", "{\"a\":7}", true},
        {"{\"a\":{\"$mod\":[3,1]}}", "{\"a\":7.9}", true},
        {"{\"a\":{\"$mod\":[3,1]}}", "{\"a\":8}", false},
    };
    RUN(cases);
}

Test(matcher, logical_operators_and_regex)
{
    static const Case cases[] = {
        {"{\"$or\":[{\"a\":1},{\"b\":2}]}", "{\"b\":2}", true},
        {"{\"$or\":[{\"a\":1},{\"b\":2}]}", "{\"c\":2}", false},
        {"{\"$and\":[{\"a\":1},{\"b\":2}]}", "{\"a\":1}", false},
        {"{\"$and\":[{\"a\":{\"$gt\":1}},{\"a\":{\"$lt\":3}}]}", "{\"a\":2}", true},
        {"{\"$nor\":[{\"a\":1},{\"b\":2}]}", "{\"c\":3}", true},
        {"{\"$nor\":[{\"a\":1},{\"b\":2}]}", "{\"a\":1}", false},
        {"{\"a\":{\"$not\":{\"$gt\":5}}}", "{\"a\":3}", true},
        {"{\"a\":{\"$not\":{\"$gt\":5}}}", "{\"a\":7}", false},
        {"{\"a\":{\"$not\":{\"$gt\":5}}}", "{}", true},
        {"{\"a\":{\"$not\":{\"$regularExpression\":{\"pattern\":\"^a\",\"options\":\"\"}}}}", "{\"a\":\"b\"}", true},
        {"{\"a\":{\"$regex\":\"^an\",\"$options\":\"i\"}}", "{\"a\":\"ANA\"}", true},
        {"{\"a\":{\"$regex\":\"^an\"}}", "{\"a\":[\"x\",\"ana\"]}", true},
        {"{\"a\":{\"$regex\":\"^an\"}}", "{\"a\":\"banana\"}", false},
        {"{\"a\":{\"$regex\":\"^an\"}}", "{\"a\":5}", false},
        {"{\"a\":{\"$regularExpression\":{\"pattern\":\"na$\",\"options\":\"\"}}}", "{\"a\":\"banana\"}", true},
        {"{\"a\":{\"$regex\":{\"$regularExpression\":{\"pattern\":\"A\",\"options\":\"i\"}}}}", "{\"a\":\"a\"}", true},
        {"{\"nome\":{\"$regex\":\"^an\"},\"idade\":{\"$gte\":18}}", "{\"nome\":\"ana\",\"idade\":30}", true},
    };
    RUN(cases);
}

static void expect_error(const char *filter, const char *fragment)
{
    BsonDoc f = parse(filter);
    Matcher *m = NULL;
    NsError err;
    ns_error_clear(&err);
    cr_assert_neq(matcher_compile(f.data, f.len, &m, &err), NOSQLITE_OK, "accepted %s", filter);
    cr_assert_null(m);
    cr_assert_neq(err.code, 0);
    cr_assert_not_null(strstr(err.msg, fragment), "%s: %s", filter, err.msg);
    bson_doc_free(&f);
}

Test(matcher, invalid_filters)
{
    expect_error("{\"a\":{\"$foo\":1}}", "unknown operator: $foo");
    expect_error("{\"a\":{\"$gt\":1,\"b\":2}}", "unknown operator: b");
    expect_error("{\"$foo\":1}", "unknown top level operator: $foo");
    expect_error("{\"a\":{\"$in\":1}}", "$in needs an array");
    expect_error("{\"a\":{\"$in\":[{\"$gt\":1}]}}", "cannot nest $ under $in");
    expect_error("{\"$or\":[]}", "$or must be a nonempty array");
    expect_error("{\"$and\":[1]}", "entries must be objects");
    expect_error("{\"a\":{\"$size\":-1}}", "may not be negative");
    expect_error("{\"a\":{\"$size\":\"x\"}}", "$size needs a number");
    expect_error("{\"a\":{\"$type\":\"nope\"}}", "Unknown type name alias");
    expect_error("{\"a\":{\"$not\":1}}", "$not needs a regex or a document");
    expect_error("{\"a\":{\"$not\":{}}}", "$not cannot be empty");
    expect_error("{\"a\":{\"$options\":\"i\"}}", "$options needs a $regex");
    expect_error("{\"a\":{\"$regex\":\"(\"}}", "Regular expression is invalid");
    expect_error("{\"a\":{\"$regex\":\"a\",\"$options\":\"q\"}}", "invalid flag");
    expect_error("{\"a\":{\"$mod\":[0,1]}}", "divisor cannot be 0");
    expect_error("{\"a\":{\"$ne\":{\"$regularExpression\":{\"pattern\":\"x\",\"options\":\"\"}}}}", "regex as arg to $ne");
    expect_error("{\"$expr\":{\"$eq\":[1,1]}}", "not supported");
    expect_error("{\"a..b\":1}", "invalid field path");
    expect_error("{\"a\":{\"$elemMatch\":1}}", "$elemMatch needs an Object");
}

Test(matcher, regex_step_limit_is_reported)
{
    BsonDoc f = parse("{\"a\":{\"$regex\":\"(a*)*b\"}}");
    BsonDoc d = parse("{\"a\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}");
    Matcher *m = NULL;
    cr_assert_eq(matcher_compile(f.data, f.len, &m, NULL), NOSQLITE_OK);
    cr_assert_not(matcher_matches(m, d.data, d.len));
    NsError err;
    cr_assert(matcher_failed(m, &err));
    cr_assert_not_null(strstr(err.msg, "too complex"));
    matcher_free(m);
    bson_doc_free(&f);
    bson_doc_free(&d);
}
