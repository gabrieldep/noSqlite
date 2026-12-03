#include <criterion/criterion.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "bson/bson.h"
#include "core/util/bytes.h"
#include "errors/storage_error.h"
#include "platform/platform.h"

static BsonDoc finish(BsonBuilder *b)
{
    BsonDoc d = {0};
    cr_assert_eq(bson_builder_finish(b, &d), NOSQLITE_OK);
    cr_assert_eq(bson_validate(d.data, d.len, BSON_MAX_DOC_SIZE), NOSQLITE_OK);
    return d;
}

static BsonValue get(const BsonDoc *d, const char *path)
{
    BsonValue v;
    cr_assert(bson_find_path(d->data, d->len, path, &v), "missing %s", path);
    return v;
}

Test(bson, demo_document_round_trip)
{
    uint8_t oid[12];
    bson_oid_generate(oid);

    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_oid(&b, "_id", oid);
    bson_begin_array(&b, "tags");
    bson_append_string(&b, NULL, "a");
    bson_append_string(&b, NULL, "b");
    bson_end(&b);
    bson_begin_document(&b, "dono");
    bson_append_string(&b, "nome", "ana");
    bson_end(&b);
    BsonDoc d = finish(&b);

    BsonValue v = get(&d, "_id");
    cr_assert_eq(v.type, BSON_TYPE_OID);
    cr_assert_eq(memcmp(v.v.oid, oid, 12), 0);
    v = get(&d, "tags");
    cr_assert_eq(v.type, BSON_TYPE_ARRAY);
    cr_assert_eq(bson_count_keys(v.v.doc.data, v.v.doc.len), 2);
    v = get(&d, "tags.0");
    cr_assert_str_eq(v.v.str.data, "a");
    v = get(&d, "tags.1");
    cr_assert_str_eq(v.v.str.data, "b");
    v = get(&d, "dono.nome");
    cr_assert_eq(v.type, BSON_TYPE_STRING);
    cr_assert_str_eq(v.v.str.data, "ana");
    cr_assert_eq(v.v.str.len, 3);
    cr_assert_not(bson_find_path(d.data, d.len, "dono.idade", &v));
    cr_assert_not(bson_find_path(d.data, d.len, "tags.2", &v));
    cr_assert_not(bson_find_path(d.data, d.len, "dono.nome.x", &v));

    BsonIter it;
    cr_assert(bson_iter_init(&it, d.data, d.len));
    const char *keys[] = {"_id", "tags", "dono"};
    for (int i = 0; i < 3; i++) {
        cr_assert(bson_iter_next(&it));
        cr_assert_str_eq(it.key, keys[i]);
    }
    cr_assert_not(bson_iter_next(&it));
    cr_assert_not(it.error);
    bson_doc_free(&d);
}

Test(bson, every_type_round_trips)
{
    uint8_t oid[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    uint8_t dec[16];
    cr_assert(bson_dec128_from_string("1.5", 3, dec));
    const uint8_t uuid[16] = {0x12, 0x34};

    BsonBuilder scope_b;
    bson_builder_init(&scope_b);
    bson_append_int32(&scope_b, "x", 1);
    BsonDoc scope = finish(&scope_b);

    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_double(&b, "double", 2.5);
    bson_append_string_n(&b, "string", "a\0b", 3);
    bson_begin_document(&b, "doc");
    bson_append_null(&b, "n");
    bson_end(&b);
    bson_begin_array(&b, "arr");
    bson_append_int32(&b, "ignored", 7);
    bson_end(&b);
    bson_append_binary(&b, "uuid", BSON_SUBTYPE_UUID, uuid, sizeof(uuid));
    bson_append_undefined(&b, "undefined");
    bson_append_oid(&b, "oid", oid);
    bson_append_bool(&b, "bool", true);
    bson_append_datetime(&b, "date", -1234567);
    bson_append_null(&b, "null");
    bson_append_regex(&b, "regex", "^an", "i");
    bson_append_dbpointer(&b, "dbptr", "db.c", oid);
    bson_append_code(&b, "code", "function(){}");
    bson_append_symbol(&b, "symbol", "sym");
    bson_append_codewscope(&b, "codews", "x+1", scope.data, scope.len);
    bson_append_int32(&b, "int32", -42);
    bson_append_timestamp(&b, "ts", 1700000000u, 7);
    bson_append_int64(&b, "int64", INT64_MIN);
    bson_append_decimal128(&b, "dec", dec);
    bson_append_minkey(&b, "min");
    bson_append_maxkey(&b, "max");
    BsonDoc d = finish(&b);

    BsonValue v;
    v = get(&d, "double");   cr_assert_eq(v.type, BSON_TYPE_DOUBLE); cr_assert_float_eq(v.v.dbl, 2.5, 0);
    v = get(&d, "string");   cr_assert_eq(v.v.str.len, 3); cr_assert_eq(memcmp(v.v.str.data, "a\0b", 3), 0);
    v = get(&d, "doc.n");    cr_assert_eq(v.type, BSON_TYPE_NULL);
    v = get(&d, "arr.0");    cr_assert_eq(v.v.i32, 7);
    v = get(&d, "uuid");     cr_assert_eq(v.v.bin.subtype, 4); cr_assert_eq(v.v.bin.len, 16);
    cr_assert_eq(v.v.bin.data[1], 0x34);
    v = get(&d, "undefined"); cr_assert_eq(v.type, BSON_TYPE_UNDEFINED);
    v = get(&d, "oid");      cr_assert_eq(memcmp(v.v.oid, oid, 12), 0);
    v = get(&d, "bool");     cr_assert(v.v.boolean);
    v = get(&d, "date");     cr_assert_eq(v.v.datetime, -1234567);
    v = get(&d, "regex");    cr_assert_str_eq(v.v.regex.pattern, "^an"); cr_assert_str_eq(v.v.regex.options, "i");
    v = get(&d, "dbptr");    cr_assert_str_eq(v.v.dbptr.ns, "db.c"); cr_assert_eq(v.v.dbptr.oid[11], 12);
    v = get(&d, "code");     cr_assert_eq(v.type, BSON_TYPE_CODE); cr_assert_str_eq(v.v.str.data, "function(){}");
    v = get(&d, "symbol");   cr_assert_eq(v.type, BSON_TYPE_SYMBOL);
    v = get(&d, "codews");   cr_assert_str_eq(v.v.codews.code, "x+1"); cr_assert_eq(v.v.codews.scope_len, scope.len);
    v = get(&d, "int32");    cr_assert_eq(v.v.i32, -42);
    v = get(&d, "ts");       cr_assert_eq(v.v.ts.seconds, 1700000000u); cr_assert_eq(v.v.ts.increment, 7);
    v = get(&d, "int64");    cr_assert_eq(v.v.i64, INT64_MIN);
    v = get(&d, "dec");      cr_assert_eq(memcmp(v.v.dec128, dec, 16), 0);
    v = get(&d, "min");      cr_assert_eq(v.type, BSON_TYPE_MINKEY);
    v = get(&d, "max");      cr_assert_eq(v.type, BSON_TYPE_MAXKEY);

    /* Copying every element into a new builder reproduces the same bytes. */
    BsonBuilder copy;
    bson_builder_init(&copy);
    BsonIter it;
    bson_iter_init(&it, d.data, d.len);
    while (bson_iter_next(&it)) {
        cr_assert(bson_append_iter(&copy, &it));
    }
    BsonDoc d2 = finish(&copy);
    cr_assert_eq(d2.len, d.len);
    cr_assert_eq(memcmp(d2.data, d.data, d.len), 0);
    cr_assert_eq(bson_compare_docs(d.data, d.len, d2.data, d2.len), 0);

    bson_doc_free(&d2);
    bson_doc_free(&d);
    bson_doc_free(&scope);
}

Test(bson, truncated_and_malformed_buffers_are_rejected)
{
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_string(&b, "name", "ana");
    bson_begin_document(&b, "sub");
    bson_append_int64(&b, "n", 5);
    bson_begin_array(&b, "a");
    bson_append_bool(&b, NULL, false);
    bson_end(&b);
    bson_end(&b);
    BsonDoc d = finish(&b);

    /* Every truncation, with the length field patched to match, is invalid. */
    uint8_t *buf = malloc(d.len);
    for (size_t n = 0; n < d.len; n++) {
        memcpy(buf, d.data, n);
        if (n >= 4) {
            put_u32(buf, (uint32_t)n);
        }
        cr_assert_neq(bson_validate(buf, n, BSON_MAX_DOC_SIZE), NOSQLITE_OK, "length %zu", n);
    }
    /* Flipping any single byte must never crash the validator or iterator. */
    for (size_t i = 0; i < d.len; i++) {
        for (int bit = 0; bit < 8; bit++) {
            memcpy(buf, d.data, d.len);
            buf[i] ^= (uint8_t)(1u << bit);
            (void)bson_validate(buf, d.len, BSON_MAX_DOC_SIZE);
            BsonIter it;
            if (bson_iter_init(&it, buf, d.len)) {
                while (bson_iter_next(&it)) {
                }
            }
        }
    }
    free(buf);

    static const uint8_t bad_bool[] = {9, 0, 0, 0, 0x08, 'b', 0, 2, 0};
    cr_assert_eq(bson_validate(bad_bool, sizeof(bad_bool), 0), NOSQLITE_ERR_DOC_INVALID);
    static const uint8_t no_nul[] = {14, 0, 0, 0, 0x02, 's', 0, 2, 0, 0, 0, 'a', 'b', 0};
    cr_assert_eq(bson_validate(no_nul, sizeof(no_nul), 0), NOSQLITE_ERR_DOC_INVALID);
    static const uint8_t negative_len[] = {13, 0, 0, 0, 0x02, 's', 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0};
    cr_assert_eq(bson_validate(negative_len, sizeof(negative_len), 0), NOSQLITE_ERR_DOC_INVALID);
    static const uint8_t unknown_type[] = {8, 0, 0, 0, 0x55, 'x', 0, 0};
    cr_assert_eq(bson_validate(unknown_type, sizeof(unknown_type), 0), NOSQLITE_ERR_DOC_INVALID);
    static const uint8_t wrong_len[] = {6, 0, 0, 0, 0, 0};
    cr_assert_eq(bson_validate(wrong_len, 5, 0), NOSQLITE_ERR_DOC_INVALID);
    static const uint8_t no_terminator[] = {5, 0, 0, 0, 1};
    cr_assert_eq(bson_validate(no_terminator, 5, 0), NOSQLITE_ERR_DOC_INVALID);
    static const uint8_t empty[] = {5, 0, 0, 0, 0};
    cr_assert_eq(bson_validate(empty, 5, 0), NOSQLITE_OK);
    cr_assert(bson_is_empty(empty, 5));
    cr_assert_eq(bson_validate(d.data, d.len, d.len - 1), NOSQLITE_ERR_DOC_TOO_LARGE);
    bson_doc_free(&d);
}

/* Raw document nested `levels` deep: {a: {a: ... {} }}. Every outer level
 * adds 8 bytes (length, type, "a", NUL, terminator); the innermost is 5. */
static uint8_t *nested(int levels, size_t *out_len)
{
    size_t total = 5 + 8 * (size_t)(levels - 1);
    uint8_t *p = calloc(1, total);
    for (int k = 0; k < levels; k++) {
        size_t off = 7 * (size_t)k;
        put_u32(p + off, (uint32_t)(total - 8 * (size_t)k));
        if (k < levels - 1) {
            p[off + 4] = 0x03;
            p[off + 5] = 'a';
        }
    }
    *out_len = total;
    return p;
}

Test(bson, nesting_depth_is_limited)
{
    size_t len;
    uint8_t *ok = nested(BSON_MAX_DEPTH, &len);
    cr_assert_eq(bson_validate(ok, len, 0), NOSQLITE_OK);
    free(ok);

    uint8_t *deep = nested(BSON_MAX_DEPTH + 1, &len);
    cr_assert_eq(bson_validate(deep, len, 0), NOSQLITE_ERR_DOC_INVALID);
    free(deep);

    BsonBuilder b;
    bson_builder_init(&b);
    int opened = 0;
    while (bson_begin_document(&b, "a")) {
        opened++;
    }
    cr_assert_eq(opened, BSON_MAX_DEPTH - 1, "root + 99 levels");
    cr_assert_eq(bson_builder_error(&b), NOSQLITE_ERR_DOC_INVALID);
    BsonDoc d;
    cr_assert_neq(bson_builder_finish(&b, &d), NOSQLITE_OK);
    bson_builder_free(&b);
}

Test(bson, builder_errors_and_limits)
{
    BsonBuilder b;
    bson_builder_init(&b);
    cr_assert_not(bson_end(&b), "root cannot be closed with bson_end");
    bson_builder_reset(&b);
    cr_assert_not(bson_append_int32(&b, NULL, 1), "documents need keys");
    bson_builder_reset(&b);
    bson_begin_array(&b, "a");
    BsonDoc d;
    cr_assert_eq(bson_builder_finish(&b, &d), NOSQLITE_ERR_INVALID_ARGUMENT, "open level");
    bson_builder_free(&b);

    bson_builder_init_max(&b, 64);
    char big[100];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    cr_assert_not(bson_append_string(&b, "s", big));
    cr_assert_eq(bson_builder_error(&b), NOSQLITE_ERR_DOC_TOO_LARGE);
    bson_builder_free(&b);

    /* Rollback removes the last element. */
    bson_builder_init(&b);
    bson_append_int32(&b, "keep", 1);
    uint32_t mark = bson_builder_mark(&b);
    bson_append_int32(&b, "drop", 2);
    bson_builder_rollback(&b, mark);
    bson_append_int32(&b, "after", 3);
    d = finish(&b);
    cr_assert_eq(bson_count_keys(d.data, d.len), 2);
    cr_assert_not(bson_find(d.data, d.len, "drop", NULL));
    cr_assert_str_eq(bson_first_key(d.data, d.len), "keep");
    bson_doc_free(&d);
    bson_builder_free(&b);
}

static int cmp(BsonValue a, BsonValue b)
{
    int c = bson_compare(&a, &b);
    int r = bson_compare(&b, &a);
    cr_assert_eq(c, -r, "comparison must be antisymmetric");
    return c;
}

Test(bson, comparison_follows_mongodb_type_order)
{
    BsonValue minkey = {.type = BSON_TYPE_MINKEY};
    BsonValue maxkey = {.type = BSON_TYPE_MAXKEY};
    BsonValue undef = {.type = BSON_TYPE_UNDEFINED};
    BsonValue oid = {.type = BSON_TYPE_OID};
    BsonValue date = {.type = BSON_TYPE_DATETIME};
    BsonValue ts = {.type = BSON_TYPE_TIMESTAMP};
    BsonValue regex = {.type = BSON_TYPE_REGEX};
    regex.v.regex.pattern = "a";
    regex.v.regex.options = "";
    BsonValue bin = {.type = BSON_TYPE_BINARY};
    static const uint8_t empty_doc[] = {5, 0, 0, 0, 0};
    BsonValue doc = bson_document_value(empty_doc, 5, false);
    BsonValue arr = bson_document_value(empty_doc, 5, true);

    BsonValue order[] = {minkey, undef, bson_null(), bson_int32(5), bson_string("a"), doc, arr,
                         bin, oid, bson_bool(false), date, ts, regex, maxkey};
    size_t n = sizeof(order) / sizeof(order[0]);
    for (size_t i = 0; i + 1 < n; i++) {
        cr_assert_lt(cmp(order[i], order[i + 1]), 0, "position %zu", i);
    }
    cr_assert_eq(cmp(minkey, minkey), 0);
}

Test(bson, numbers_compare_across_types)
{
    cr_assert_eq(cmp(bson_int32(1), bson_int64(1)), 0);
    cr_assert_eq(cmp(bson_int32(1), bson_double(1.0)), 0);
    cr_assert_lt(cmp(bson_int32(1), bson_double(1.5)), 0);
    cr_assert_gt(cmp(bson_int64(2), bson_double(1.5)), 0);
    cr_assert_lt(cmp(bson_int64(-3), bson_int32(2)), 0);
    /* 2^53 + 1 is not representable as a double: comparison stays exact. */
    cr_assert_gt(cmp(bson_int64(9007199254740993LL), bson_double(9007199254740992.0)), 0);
    cr_assert_lt(cmp(bson_int64(INT64_MAX), bson_double(1e19)), 0);
    cr_assert_gt(cmp(bson_int64(INT64_MIN), bson_double(-1e19)), 0);
    /* NaN is below every number and equal to itself. */
    cr_assert_lt(cmp(bson_double(NAN), bson_double(-INFINITY)), 0);
    cr_assert_lt(cmp(bson_double(NAN), bson_int64(INT64_MIN)), 0);
    cr_assert_eq(cmp(bson_double(NAN), bson_double(NAN)), 0);
    cr_assert_eq(cmp(bson_double(-0.0), bson_int32(0)), 0);

    uint8_t dec[16];
    bson_dec128_from_string("2.5", 3, dec);
    BsonValue d = {.type = BSON_TYPE_DECIMAL128};
    memcpy(d.v.dec128, dec, 16);
    cr_assert_eq(cmp(d, bson_double(2.5)), 0);
    cr_assert_gt(cmp(d, bson_int32(2)), 0);
}

Test(bson, strings_documents_and_arrays_compare)
{
    cr_assert_lt(cmp(bson_string("abc"), bson_string("abd")), 0);
    cr_assert_lt(cmp(bson_string("ab"), bson_string("abc")), 0);
    cr_assert_lt(cmp(bson_string("B"), bson_string("a")), 0, "binary order, no collation");
    cr_assert_eq(cmp(bson_string_n("a\0b", 3), bson_string_n("a\0b", 3)), 0);

    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_int32(&b, "a", 1);
    bson_append_int32(&b, "b", 2);
    BsonDoc ab = finish(&b);
    bson_append_int32(&b, "a", 1);
    BsonDoc a = finish(&b);
    bson_append_int32(&b, "b", 2);
    bson_append_int32(&b, "a", 1);
    BsonDoc ba = finish(&b);
    bson_append_int64(&b, "a", 1);
    bson_append_double(&b, "b", 2.0);
    BsonDoc ab_other_types = finish(&b);
    bson_builder_free(&b);

    cr_assert_lt(bson_compare_docs(a.data, a.len, ab.data, ab.len), 0, "prefix is smaller");
    cr_assert_neq(bson_compare_docs(ab.data, ab.len, ba.data, ba.len), 0, "field order matters");
    cr_assert_eq(bson_compare_docs(ab.data, ab.len, ab_other_types.data, ab_other_types.len), 0);
    bson_doc_free(&ab);
    bson_doc_free(&a);
    bson_doc_free(&ba);
    bson_doc_free(&ab_other_types);
}

static void key_of(BsonValue v, Buf *out)
{
    buf_clear(out);
    cr_assert(bson_key_append(out, &v));
}

Test(bson, canonical_keys_normalize_numbers)
{
    Buf k1, k2;
    buf_init(&k1);
    buf_init(&k2);
    key_of(bson_int32(1), &k1);
    key_of(bson_int64(1), &k2);
    cr_assert(k1.len == k2.len && memcmp(k1.data, k2.data, k1.len) == 0);
    key_of(bson_double(1.0), &k2);
    cr_assert(k1.len == k2.len && memcmp(k1.data, k2.data, k1.len) == 0);
    key_of(bson_double(1.5), &k2);
    cr_assert(k1.len != k2.len || memcmp(k1.data, k2.data, k1.len) != 0);
    key_of(bson_string("1"), &k2);
    cr_assert(k1.len != k2.len || memcmp(k1.data, k2.data, k1.len) != 0);
    key_of(bson_double(-0.0), &k1);
    key_of(bson_int32(0), &k2);
    cr_assert(k1.len == k2.len && memcmp(k1.data, k2.data, k1.len) == 0);

    /* Inside documents too: {x: 1} and {x: 1.0} are the same _id. */
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_int32(&b, "x", 1);
    BsonDoc d1 = finish(&b);
    bson_append_double(&b, "x", 1.0);
    BsonDoc d2 = finish(&b);
    bson_builder_free(&b);
    key_of(bson_document_value(d1.data, d1.len, false), &k1);
    key_of(bson_document_value(d2.data, d2.len, false), &k2);
    cr_assert(k1.len == k2.len && memcmp(k1.data, k2.data, k1.len) == 0);
    cr_assert_eq(bson_hash(k1.data, k1.len), bson_hash(k2.data, k2.len));
    bson_doc_free(&d1);
    bson_doc_free(&d2);
    buf_free(&k1);
    buf_free(&k2);
}

Test(bson, object_ids_are_unique_and_ordered_by_time)
{
    enum { N = 2000 };
    static uint8_t ids[N][12];
    for (int i = 0; i < N; i++) {
        bson_oid_generate(ids[i]);
    }
    for (int i = 1; i < N; i++) {
        cr_assert_neq(memcmp(ids[i - 1], ids[i], 12), 0);
        cr_assert_eq(memcmp(ids[i - 1] + 4, ids[i] + 4, 5), 0, "same process random value");
    }
    uint32_t now = (uint32_t)(plat_time_now_ms() / 1000);
    uint32_t t = bson_oid_seconds(ids[0]);
    cr_assert(t <= now && now - t < 5);

    char hex[25];
    bson_oid_to_hex(ids[7], hex);
    cr_assert_eq(strlen(hex), 24);
    uint8_t back[12];
    cr_assert(bson_oid_from_hex(hex, 24, back));
    cr_assert_eq(memcmp(back, ids[7], 12), 0);
    cr_assert(bson_oid_from_hex("507F1F77BCF86CD799439011", 24, back));
    cr_assert_eq(back[0], 0x50);
    cr_assert_not(bson_oid_from_hex("507f1f77bcf86cd79943901", 23, back));
    cr_assert_not(bson_oid_from_hex("507f1f77bcf86cd79943901g", 24, back));
}

static void dec_round_trip(const char *in, const char *expected)
{
    uint8_t d[16];
    cr_assert(bson_dec128_from_string(in, strlen(in), d), "parse %s", in);
    char out[BSON_DEC128_STRING];
    bson_dec128_to_string(d, out);
    cr_assert_str_eq(out, expected, "%s", in);
}

Test(bson, decimal128_text_conversion)
{
    uint8_t d[16];
    cr_assert(bson_dec128_from_string("1", 1, d));
    cr_assert_eq(get_u64(d), 1);
    cr_assert_eq(get_u64(d + 8), 0x3040000000000000ULL);
    cr_assert(bson_dec128_from_string("-1", 2, d));
    cr_assert_eq(get_u64(d + 8), 0xB040000000000000ULL);

    dec_round_trip("0", "0");
    dec_round_trip("-0", "-0");
    dec_round_trip("1.0", "1.0");
    dec_round_trip("100", "100");
    dec_round_trip("1E+2", "1E+2");
    dec_round_trip("0.001", "0.001");
    dec_round_trip("0.000001", "0.000001");
    dec_round_trip("0.0000001", "1E-7");
    dec_round_trip("-0.0", "-0.0");
    dec_round_trip("12345678901234567890123456789012.34", "12345678901234567890123456789012.34");
    dec_round_trip("1234567890123456789012345678901234", "1234567890123456789012345678901234");
    dec_round_trip("9.999999999999999999999999999999999E+6144", "9.999999999999999999999999999999999E+6144");
    dec_round_trip("1E-6176", "1E-6176");
    dec_round_trip("Infinity", "Infinity");
    dec_round_trip("-inf", "-Infinity");
    dec_round_trip("NaN", "NaN");

    cr_assert_not(bson_dec128_from_string("12345678901234567890123456789012345", 35, d), "35 digits");
    cr_assert_not(bson_dec128_from_string("1E+7000", 7, d));
    cr_assert_not(bson_dec128_from_string("abc", 3, d));
    cr_assert_not(bson_dec128_from_string("1.2.3", 5, d));
    cr_assert_not(bson_dec128_from_string("", 0, d));

    cr_assert(bson_dec128_from_string("1.5", 3, d));
    cr_assert_float_eq(bson_dec128_to_double(d), 1.5, 0);
    cr_assert(bson_dec128_from_string("NaN", 3, d));
    cr_assert(bson_dec128_is_nan(d));
}

Test(bson, numbers_and_truthiness)
{
    int64_t i;
    BsonValue v = bson_double(3.0);
    cr_assert(bson_as_int64(&v, &i));
    cr_assert_eq(i, 3);
    v = bson_double(3.5);
    cr_assert_not(bson_as_int64(&v, &i));
    v = bson_double(1e30);
    cr_assert_not(bson_as_int64(&v, &i));
    v = bson_string("1");
    cr_assert_not(bson_is_number(&v));
    cr_assert(bson_is_truthy(&v));
    v = bson_int32(0);
    cr_assert_not(bson_is_truthy(&v));
    v = bson_null();
    cr_assert_not(bson_is_truthy(&v));

    cr_assert_str_eq(bson_type_name(BSON_TYPE_OID), "objectId");
    cr_assert_str_eq(bson_type_name(BSON_TYPE_INT64), "long");
    cr_assert_eq(bson_type_from_name("date", 4), BSON_TYPE_DATETIME);
    cr_assert_eq(bson_type_from_name("minKey", 6), BSON_TYPE_MINKEY);
    cr_assert_eq(bson_type_from_name("number", 6), -1);
}
