#include <criterion/criterion.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bson/bson.h"
#include "bson/json.h"
#include "errors/storage_error.h"

static BsonDoc parse(const char *text)
{
    BsonDoc d = {0};
    JsonError err;
    int rc = json_to_bson(text, strlen(text), &d, &err);
    cr_assert_eq(rc, NOSQLITE_OK, "parse failed at %d:%d: %s", err.line, err.column, err.message);
    cr_assert_eq(bson_validate(d.data, d.len, BSON_MAX_DOC_SIZE), NOSQLITE_OK);
    return d;
}

static char *print(const BsonDoc *d, int flags)
{
    char *s = bson_to_json_string(d->data, d->len, flags);
    cr_assert_not_null(s);
    return s;
}

static void expect_error(const char *text, int line, int column, const char *fragment)
{
    BsonDoc d = {0};
    JsonError err;
    cr_assert_eq(json_to_bson(text, strlen(text), &d, &err), NOSQLITE_ERR_DOC_INVALID, "accepted: %s", text);
    cr_assert_eq(err.line, line, "line for %s: got %d (%s)", text, err.line, err.message);
    cr_assert_eq(err.column, column, "column for %s: got %d (%s)", text, err.column, err.message);
    cr_assert_not_null(strstr(err.message, fragment), "message for %s: %s", text, err.message);
}

Test(json, demo_prints_the_same_text)
{
    const char *text = "{\"nome\":\"ana\",\"idade\":30,\"tags\":[\"x\"]}";
    BsonDoc d = parse(text);
    BsonValue v;
    cr_assert(bson_find(d.data, d.len, "idade", &v));
    cr_assert_eq(v.type, BSON_TYPE_INT32);
    cr_assert(bson_find(d.data, d.len, "tags", &v));
    cr_assert_eq(v.type, BSON_TYPE_ARRAY);
    char *out = print(&d, JSON_RELAXED);
    cr_assert_str_eq(out, text);
    free(out);
    out = print(&d, JSON_SPACED);
    cr_assert_str_eq(out, "{ \"nome\": \"ana\", \"idade\": 30, \"tags\": [\"x\"] }");
    free(out);
    bson_doc_free(&d);
}

Test(json, nested_documents_round_trip)
{
    const char *text = "{\"a\":{\"b\":{\"c\":[1,{\"d\":null},[true,false]],\"e\":{}},\"f\":[]},"
                       "\"g\":-12.5,\"h\":\"\"}";
    BsonDoc d = parse(text);
    char *out = print(&d, JSON_RELAXED);
    cr_assert_str_eq(out, text);
    BsonDoc again = parse(out);
    cr_assert_eq(again.len, d.len);
    cr_assert_eq(memcmp(again.data, d.data, d.len), 0);
    BsonValue v;
    cr_assert(bson_find_path(d.data, d.len, "a.b.c.1.d", &v));
    cr_assert_eq(v.type, BSON_TYPE_NULL);
    free(out);
    bson_doc_free(&d);
    bson_doc_free(&again);

    /* Whitespace and newlines are fine anywhere between tokens. */
    d = parse(" \n{ \"x\" :\t[ 1 , 2 ]\r\n}\n ");
    out = print(&d, JSON_RELAXED);
    cr_assert_str_eq(out, "{\"x\":[1,2]}");
    free(out);
    bson_doc_free(&d);
}

Test(json, escapes_and_unicode)
{
    BsonDoc d = parse("{\"s\":\"a\\\"b\\\\c\\n\\u00e9\\ud83d\\ude00\\/\\t\\u0001\",\"k\\u00e9y\":1,\"raw\":\"ação\"}");
    BsonValue v;
    cr_assert(bson_find(d.data, d.len, "s", &v));
    const char expected[] = "a\"b\\c\n\xC3\xA9\xF0\x9F\x98\x80/\t\x01";
    cr_assert_eq(v.v.str.len, sizeof(expected) - 1);
    cr_assert_eq(memcmp(v.v.str.data, expected, sizeof(expected) - 1), 0);
    cr_assert(bson_find(d.data, d.len, "k\xC3\xA9y", &v));
    cr_assert(bson_find(d.data, d.len, "raw", &v));
    cr_assert_str_eq(v.v.str.data, "a\xC3\xA7\xC3\xA3o");

    char *out = print(&d, JSON_RELAXED);
    cr_assert_str_eq(out, "{\"s\":\"a\\\"b\\\\c\\n\xC3\xA9\xF0\x9F\x98\x80/\\t\\u0001\",\"k\xC3\xA9y\":1,"
                          "\"raw\":\"a\xC3\xA7\xC3\xA3o\"}");
    free(out);
    bson_doc_free(&d);

    /* Invalid UTF-8 in stored data is printed as U+FFFD, never raw. */
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_string_n(&b, "bad", "x\xFFy", 3);
    bson_builder_finish(&b, &d);
    out = print(&d, JSON_RELAXED);
    cr_assert_str_eq(out, "{\"bad\":\"x\\ufffdy\"}");
    free(out);
    bson_doc_free(&d);
}

Test(json, numbers_get_the_right_types)
{
    BsonDoc d = parse("{\"i\":2147483647,\"n\":-2147483648,\"l\":2147483648,\"big\":-9223372036854775808,"
                      "\"huge\":92233720368547758070,\"d\":1.5,\"e\":1e2,\"z\":0,\"f\":1.0}");
    struct {
        const char *key;
        int type;
    } cases[] = {{"i", BSON_TYPE_INT32},  {"n", BSON_TYPE_INT32},  {"l", BSON_TYPE_INT64},
                 {"big", BSON_TYPE_INT64}, {"huge", BSON_TYPE_DOUBLE}, {"d", BSON_TYPE_DOUBLE},
                 {"e", BSON_TYPE_DOUBLE}, {"z", BSON_TYPE_INT32},  {"f", BSON_TYPE_DOUBLE}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        BsonValue v;
        cr_assert(bson_find(d.data, d.len, cases[i].key, &v));
        cr_assert_eq(v.type, cases[i].type, "%s", cases[i].key);
    }
    char *out = print(&d, JSON_RELAXED);
    cr_assert_str_eq(out, "{\"i\":2147483647,\"n\":-2147483648,\"l\":2147483648,\"big\":-9223372036854775808,"
                          "\"huge\":92233720368547760000.0,\"d\":1.5,\"e\":100.0,\"z\":0,\"f\":1.0}");
    free(out);
    out = print(&d, JSON_CANONICAL);
    cr_assert_not_null(strstr(out, "\"i\":{\"$numberInt\":\"2147483647\"}"));
    cr_assert_not_null(strstr(out, "\"l\":{\"$numberLong\":\"2147483648\"}"));
    cr_assert_not_null(strstr(out, "\"d\":{\"$numberDouble\":\"1.5\"}"));
    free(out);
    bson_doc_free(&d);
}

Test(json, extended_json_wrappers)
{
    const char *text =
        "{\"_id\":{\"$oid\":\"507f1f77bcf86cd799439011\"},"
        "\"when\":{\"$date\":\"2023-11-14T22:13:20.123Z\"},"
        "\"epoch\":{\"$date\":{\"$numberLong\":\"0\"}},"
        "\"legacy_date\":{\"$date\":1000},"
        "\"long\":{\"$numberLong\":\"42\"},"
        "\"int\":{\"$numberInt\":\"-7\"},"
        "\"inf\":{\"$numberDouble\":\"-Infinity\"},"
        "\"nan\":{\"$numberDouble\":\"NaN\"},"
        "\"dec\":{\"$numberDecimal\":\"1.50\"},"
        "\"bin\":{\"$binary\":{\"base64\":\"AQID\",\"subType\":\"80\"}},"
        "\"old_bin\":{\"$binary\":\"AQID\",\"$type\":\"0\"},"
        "\"uuid\":{\"$uuid\":\"00112233-4455-6677-8899-aabbccddeeff\"},"
        "\"re\":{\"$regularExpression\":{\"pattern\":\"^an\",\"options\":\"im\"}},"
        "\"old_re\":{\"$regex\":\"x$\",\"$options\":\"i\"},"
        "\"ts\":{\"$timestamp\":{\"t\":1700000000,\"i\":3}},"
        "\"min\":{\"$minKey\":1},\"max\":{\"$maxKey\":1},\"undef\":{\"$undefined\":true},"
        "\"sym\":{\"$symbol\":\"s\"},\"code\":{\"$code\":\"f()\"},"
        "\"cws\":{\"$code\":\"g()\",\"$scope\":{\"x\":1}},"
        "\"ptr\":{\"$dbPointer\":{\"$ref\":\"db.c\",\"$id\":{\"$oid\":\"507f1f77bcf86cd799439011\"}}},"
        "\"arr\":[{\"$oid\":\"507f1f77bcf86cd799439012\"},{\"$numberLong\":\"5\"}]}";
    BsonDoc d = parse(text);
    struct {
        const char *path;
        int type;
    } cases[] = {
        {"_id", BSON_TYPE_OID},         {"when", BSON_TYPE_DATETIME},   {"epoch", BSON_TYPE_DATETIME},
        {"legacy_date", BSON_TYPE_DATETIME}, {"long", BSON_TYPE_INT64}, {"int", BSON_TYPE_INT32},
        {"inf", BSON_TYPE_DOUBLE},      {"nan", BSON_TYPE_DOUBLE},      {"dec", BSON_TYPE_DECIMAL128},
        {"bin", BSON_TYPE_BINARY},      {"old_bin", BSON_TYPE_BINARY},  {"uuid", BSON_TYPE_BINARY},
        {"re", BSON_TYPE_REGEX},        {"old_re", BSON_TYPE_REGEX},    {"ts", BSON_TYPE_TIMESTAMP},
        {"min", BSON_TYPE_MINKEY},      {"max", BSON_TYPE_MAXKEY},      {"undef", BSON_TYPE_UNDEFINED},
        {"sym", BSON_TYPE_SYMBOL},      {"code", BSON_TYPE_CODE},       {"cws", BSON_TYPE_CODEWSCOPE},
        {"ptr", BSON_TYPE_DBPOINTER},   {"arr.0", BSON_TYPE_OID},       {"arr.1", BSON_TYPE_INT64},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        BsonValue v;
        cr_assert(bson_find_path(d.data, d.len, cases[i].path, &v), "%s", cases[i].path);
        cr_assert_eq(v.type, cases[i].type, "%s: type %d", cases[i].path, v.type);
    }
    BsonValue v;
    bson_find(d.data, d.len, "when", &v);
    cr_assert_eq(v.v.datetime, 1700000000123LL);
    bson_find(d.data, d.len, "legacy_date", &v);
    cr_assert_eq(v.v.datetime, 1000);
    bson_find(d.data, d.len, "inf", &v);
    cr_assert(isinf(v.v.dbl) && v.v.dbl < 0);
    bson_find(d.data, d.len, "bin", &v);
    cr_assert_eq(v.v.bin.subtype, 0x80);
    cr_assert_eq(v.v.bin.len, 3);
    cr_assert_eq(v.v.bin.data[2], 3);
    bson_find(d.data, d.len, "uuid", &v);
    cr_assert_eq(v.v.bin.subtype, 4);
    cr_assert_eq(v.v.bin.data[15], 0xff);
    bson_find(d.data, d.len, "old_re", &v);
    cr_assert_str_eq(v.v.regex.pattern, "x$");
    bson_find(d.data, d.len, "ts", &v);
    cr_assert_eq(v.v.ts.seconds, 1700000000u);
    cr_assert_eq(v.v.ts.increment, 3);

    /* Canonical output parses back to identical bytes. */
    char *canon = print(&d, JSON_CANONICAL);
    BsonDoc again = parse(canon);
    cr_assert_eq(again.len, d.len);
    cr_assert_eq(memcmp(again.data, d.data, d.len), 0, "canonical round trip:\n%s", canon);
    free(canon);
    bson_doc_free(&again);

    /* So does the relaxed output (dates stay dates, binary stays binary). */
    char *relaxed = print(&d, JSON_RELAXED);
    cr_assert_not_null(strstr(relaxed, "\"when\":{\"$date\":\"2023-11-14T22:13:20.123Z\"}"));
    cr_assert_not_null(strstr(relaxed, "\"re\":{\"$regularExpression\":{\"pattern\":\"^an\",\"options\":\"im\"}}"));
    cr_assert_not_null(strstr(relaxed, "\"dec\":{\"$numberDecimal\":\"1.50\"}"));
    again = parse(relaxed);
    BsonValue w;
    cr_assert(bson_find(again.data, again.len, "when", &w));
    cr_assert_eq(w.type, BSON_TYPE_DATETIME);
    cr_assert_eq(w.v.datetime, 1700000000123LL);
    free(relaxed);
    bson_doc_free(&again);
    bson_doc_free(&d);
}

Test(json, query_operators_are_not_mistaken_for_wrappers)
{
    BsonDoc d = parse("{\"a\":{\"$gt\":5},\"b\":{\"$regex\":\"^x\"},\"c\":{\"$oid\":\"507f1f77bcf86cd799439011\",\"x\":1},"
                      "\"d\":{\"$type\":\"string\"}}");
    const char *paths[] = {"a.$gt", "b.$regex", "c.x", "d.$type"};
    for (size_t i = 0; i < 4; i++) {
        BsonValue v;
        cr_assert(bson_find_path(d.data, d.len, paths[i], &v), "%s", paths[i]);
    }
    bson_doc_free(&d);
}

Test(json, invalid_input_reports_line_and_column)
{
    expect_error("{\"a\": }", 1, 7, "unexpected character");
    expect_error("{\n  \"a\": 1,\n  \"b\" 2\n}", 3, 7, "expected ':'");
    expect_error("{\"a\":1} x", 1, 9, "unexpected text");
    expect_error("{\"a\":\"abc", 1, 10, "unterminated string");
    expect_error("{\"a\":\"\\q\"}", 1, 7, "invalid escape");
    expect_error("{\"a\":\"x\ny\"}", 1, 8, "control character");
    expect_error("{\"a\":tru}", 1, 6, "unexpected character");
    expect_error("{a:1}", 1, 2, "expected a string key");
    expect_error("", 1, 1, "empty input");
    expect_error("[1,2]", 1, 1, "expected a JSON object");
    expect_error("{\"a\":[1,2}", 1, 10, "expected ',' or ']'");
    expect_error("{\"a\":01}", 1, 7, "expected ',' or '}'");
    expect_error("{\"a\":1.}", 1, 8, "digits expected");
    expect_error("{\"a\":\"\\ud83d\"}", 1, 7, "surrogate");
    expect_error("{\"_id\":{\"$oid\":\"zz\"}}", 1, 21, "$oid");
    expect_error("{\"n\":{\"$numberInt\":\"3000000000\"}}", 1, 33, "$numberInt");
    expect_error("{\"d\":{\"$date\":\"yesterday\"}}", 1, 27, "ISO-8601");
}

Test(json, nesting_limit)
{
    char deep[512];
    size_t n = 0;
    for (int i = 0; i < BSON_MAX_DEPTH; i++) {
        n += (size_t)snprintf(deep + n, sizeof(deep) - n, "[");
    }
    BsonDoc d;
    JsonError err;
    /* 100 '[' inside the root object = 101 levels. */
    char text[600];
    snprintf(text, sizeof(text), "{\"a\":%s", deep);
    cr_assert_eq(json_to_bson(text, strlen(text), &d, &err), NOSQLITE_ERR_DOC_INVALID);
    cr_assert_not_null(strstr(err.message, "nesting too deep"), "%s", err.message);
}

Test(json, top_level_arrays_when_allowed)
{
    BsonDoc d;
    bool is_array = false;
    const char *text = "[{\"$match\":{\"a\":1}},{\"$limit\":2}]";
    cr_assert_eq(json_to_bson_any(text, strlen(text), &d, &is_array, NULL), NOSQLITE_OK);
    cr_assert(is_array);
    BsonValue v;
    cr_assert(bson_find_path(d.data, d.len, "1.$limit", &v));
    cr_assert_eq(v.v.i32, 2);
    Buf out;
    buf_init(&out);
    bson_array_to_json(&out, d.data, d.len, JSON_RELAXED);
    cr_assert_str_eq(buf_cstr(&out), text);
    buf_free(&out);
    bson_doc_free(&d);
}

Test(json, value_length_for_command_lines)
{
    const char *s = "{\"a\":\"}\",\"b\":[1,{\"c\":\"\\\"]\"}]} rest";
    cr_assert_eq(json_value_length(s, strlen(s)), strlen(s) - 5);
    cr_assert_eq(json_value_length("[1,[2]] x", 9), 7);
    cr_assert_eq(json_value_length("\"a b\" x", 7), 5);
    cr_assert_eq(json_value_length("123 x", 5), 3);
    cr_assert_eq(json_value_length("{\"a\":1", 6), 0, "incomplete");
}

Test(json, dates)
{
    char out[40];
    json_format_date(0, out);
    cr_assert_str_eq(out, "1970-01-01T00:00:00Z");
    json_format_date(1700000000123LL, out);
    cr_assert_str_eq(out, "2023-11-14T22:13:20.123Z");
    json_format_date(951782400000LL, out);
    cr_assert_str_eq(out, "2000-02-29T00:00:00Z");
    json_format_date(-1, out);
    cr_assert_str_eq(out, "1969-12-31T23:59:59.999Z");

    int64_t ms;
    cr_assert(json_parse_date("2023-11-14T23:13:20.123+01:00", 29, &ms));
    cr_assert_eq(ms, 1700000000123LL);
    cr_assert(json_parse_date("2023-11-14T22:13:20Z", 20, &ms));
    cr_assert_eq(ms, 1700000000000LL);
    cr_assert(json_parse_date("2000-02-29", 10, &ms));
    cr_assert_eq(ms, 951782400000LL);
    cr_assert(json_parse_date("1969-12-31T23:59:59.999Z", 24, &ms));
    cr_assert_eq(ms, -1);
    cr_assert_not(json_parse_date("2023-13-01T00:00:00Z", 20, &ms));
    cr_assert_not(json_parse_date("2023-11-14T22:13:20Q", 20, &ms));

    /* Dates outside 1970..9999 use the canonical form even in relaxed mode. */
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_datetime(&b, "d", -5);
    BsonDoc d;
    bson_builder_finish(&b, &d);
    char *text = print(&d, JSON_RELAXED);
    cr_assert_str_eq(text, "{\"d\":{\"$date\":{\"$numberLong\":\"-5\"}}}");
    free(text);
    bson_doc_free(&d);
}
