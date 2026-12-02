#define _POSIX_C_SOURCE 200809L /* open_memstream */

#include <criterion/criterion.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "core/document/document.h"
#include "errors/storage_error.h"

static void build(DocBuilder *b, uint8_t **doc, size_t *len)
{
    cr_assert_eq(doc_builder_finish(b, doc, len), NOSQLITE_OK);
    doc_builder_free(b);
}

Test(document, empty_document_is_five_bytes)
{
    DocBuilder b;
    doc_builder_init(&b);
    uint8_t *doc;
    size_t len;
    build(&b, &doc, &len);
    cr_assert_eq(len, 5);
    cr_assert_eq(doc_validate(doc, len), NOSQLITE_OK);
    DocValue v;
    cr_assert_eq(doc_get(doc, len, "x", &v), NOSQLITE_ERR_NOT_FOUND);
    free(doc);
}

Test(document, round_trip_every_type)
{
    Uuid id;
    cr_assert_eq(uuid_generate(&id), NOSQLITE_OK);

    DocBuilder b;
    doc_builder_init(&b);
    doc_builder_add_null(&b, "n");
    doc_builder_add_bool(&b, "t", true);
    doc_builder_add_bool(&b, "f", false);
    doc_builder_add_int32(&b, "i32", -123456);
    doc_builder_add_int64(&b, "i64", INT64_MIN);
    doc_builder_add_double(&b, "d", 3.14159);
    doc_builder_add_string(&b, "s", "olá mundo");
    doc_builder_add_string(&b, "empty", "");
    doc_builder_add_uuid(&b, "u", &id);
    uint8_t *doc;
    size_t len;
    build(&b, &doc, &len);

    cr_assert_eq(doc_validate(doc, len), NOSQLITE_OK);
    DocValue v;

    cr_assert_eq(doc_get(doc, len, "n", &v), NOSQLITE_OK);
    cr_assert_eq(v.type, DOC_NULL);
    cr_assert_eq(doc_get(doc, len, "t", &v), NOSQLITE_OK);
    cr_assert_eq(v.type, DOC_BOOL);
    cr_assert(v.as.boolean);
    cr_assert_eq(doc_get(doc, len, "f", &v), NOSQLITE_OK);
    cr_assert_not(v.as.boolean);
    cr_assert_eq(doc_get(doc, len, "i32", &v), NOSQLITE_OK);
    cr_assert_eq(v.type, DOC_INT32);
    cr_assert_eq(v.as.i32, -123456);
    cr_assert_eq(doc_get(doc, len, "i64", &v), NOSQLITE_OK);
    cr_assert_eq(v.type, DOC_INT64);
    cr_assert_eq(v.as.i64, INT64_MIN);
    cr_assert_eq(doc_get(doc, len, "d", &v), NOSQLITE_OK);
    cr_assert_eq(v.type, DOC_DOUBLE);
    cr_assert_float_eq(v.as.dbl, 3.14159, 1e-12);
    cr_assert_eq(doc_get(doc, len, "s", &v), NOSQLITE_OK);
    cr_assert_eq(v.type, DOC_STRING);
    cr_assert_str_eq(v.as.str.data, "olá mundo");
    cr_assert_eq(v.as.str.length, strlen("olá mundo"));
    cr_assert_eq(doc_get(doc, len, "empty", &v), NOSQLITE_OK);
    cr_assert_eq(v.as.str.length, 0);
    cr_assert_eq(doc_get(doc, len, "u", &v), NOSQLITE_OK);
    cr_assert_eq(v.type, DOC_UUID);
    cr_assert(uuid_equals(&v.as.uuid, &id));
    cr_assert_eq(doc_get(doc, len, "missing", &v), NOSQLITE_ERR_NOT_FOUND);
    free(doc);
}

Test(document, iteration_preserves_insertion_order)
{
    DocBuilder b;
    doc_builder_init(&b);
    doc_builder_add_int32(&b, "a", 1);
    doc_builder_add_int32(&b, "b", 2);
    doc_builder_add_int32(&b, "c", 3);
    uint8_t *doc;
    size_t len;
    build(&b, &doc, &len);

    DocIter it;
    cr_assert_eq(doc_iter_init(&it, doc, len), NOSQLITE_OK);
    const char *key;
    DocValue v;
    const char *expected[] = {"a", "b", "c"};
    for (int i = 0; i < 3; i++) {
        cr_assert_eq(doc_iter_next(&it, &key, &v), 1);
        cr_assert_str_eq(key, expected[i]);
        cr_assert_eq(v.as.i32, i + 1);
    }
    cr_assert_eq(doc_iter_next(&it, &key, &v), 0);
    free(doc);
}

Test(document, builder_rejects_bad_keys_and_nulls)
{
    DocBuilder b;
    doc_builder_init(&b);
    cr_assert_eq(doc_builder_add_int32(&b, "", 1), NOSQLITE_ERR_INVALID_ARGUMENT);
    uint8_t *doc;
    size_t len;
    cr_assert_neq(doc_builder_finish(&b, &doc, &len), NOSQLITE_OK); /* sticky error */
    doc_builder_free(&b);

    doc_builder_init(&b);
    cr_assert_eq(doc_builder_add_string(&b, "k", NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
    doc_builder_free(&b);

    char long_key[DOC_MAX_KEY_LEN + 2];
    memset(long_key, 'k', sizeof(long_key));
    long_key[sizeof(long_key) - 1] = '\0';
    doc_builder_init(&b);
    cr_assert_eq(doc_builder_add_null(&b, long_key), NOSQLITE_ERR_INVALID_ARGUMENT);
    doc_builder_free(&b);
}

Test(document, builder_grows_for_large_documents)
{
    DocBuilder b;
    doc_builder_init(&b);
    char key[32];
    for (int i = 0; i < 500; i++) {
        snprintf(key, sizeof(key), "field%d", i);
        cr_assert_eq(doc_builder_add_int64(&b, key, i * 1000LL), NOSQLITE_OK);
    }
    uint8_t *doc;
    size_t len;
    build(&b, &doc, &len);
    cr_assert_eq(doc_validate(doc, len), NOSQLITE_OK);
    DocValue v;
    cr_assert_eq(doc_get(doc, len, "field499", &v), NOSQLITE_OK);
    cr_assert_eq(v.as.i64, 499000);
    free(doc);
}

Test(document, validate_rejects_malformed_buffers)
{
    DocBuilder b;
    doc_builder_init(&b);
    doc_builder_add_string(&b, "name", "ana");
    doc_builder_add_int32(&b, "age", 30);
    uint8_t *doc;
    size_t len;
    build(&b, &doc, &len);
    cr_assert_eq(doc_validate(doc, len), NOSQLITE_OK);

    /* Every strict truncation must be rejected, never crash. */
    for (size_t cut = 0; cut < len; cut++) {
        cr_assert_neq(doc_validate(doc, cut), NOSQLITE_OK, "cut=%zu", cut);
    }

    uint8_t *copy = malloc(len);
    memcpy(copy, doc, len);
    copy[4] = 0x7F; /* unknown element type */
    cr_assert_eq(doc_validate(copy, len), NOSQLITE_ERR_DOC_INVALID);

    memcpy(copy, doc, len);
    copy[len - 1] = 1; /* missing terminator */
    cr_assert_eq(doc_validate(copy, len), NOSQLITE_ERR_DOC_INVALID);

    memcpy(copy, doc, len);
    copy[0] = (uint8_t)(copy[0] + 1); /* size header mismatch */
    cr_assert_eq(doc_validate(copy, len), NOSQLITE_ERR_DOC_INVALID);

    /* String length claiming more bytes than available. */
    memcpy(copy, doc, len);
    copy[4 + 1 + 5] = 0xFF; /* low byte of string size: 'S' + "name\0" */
    cr_assert_eq(doc_validate(copy, len), NOSQLITE_ERR_DOC_INVALID);

    free(copy);
    free(doc);
}

Test(document, ensure_id_generates_and_prepends)
{
    DocBuilder b;
    doc_builder_init(&b);
    doc_builder_add_string(&b, "name", "ana");
    uint8_t *doc;
    size_t len;
    build(&b, &doc, &len);

    uint8_t *full;
    size_t full_len;
    Uuid id;
    cr_assert_eq(doc_ensure_id(doc, len, &full, &full_len, &id), NOSQLITE_OK);
    cr_assert_eq(full_len, len + 1 + 4 + UUID_SIZE);
    cr_assert_eq(doc_validate(full, full_len), NOSQLITE_OK);

    Uuid stored;
    cr_assert_eq(doc_get_id(full, full_len, &stored), NOSQLITE_OK);
    cr_assert(uuid_equals(&id, &stored));
    DocValue v;
    cr_assert_eq(doc_get(full, full_len, "name", &v), NOSQLITE_OK);
    cr_assert_str_eq(v.as.str.data, "ana");

    free(full);
    free(doc);
}

Test(document, ensure_id_keeps_existing_id_and_rejects_wrong_type)
{
    Uuid mine;
    uuid_generate(&mine);
    DocBuilder b;
    doc_builder_init(&b);
    doc_builder_add_uuid(&b, "_id", &mine);
    uint8_t *doc;
    size_t len;
    build(&b, &doc, &len);

    uint8_t *full;
    size_t full_len;
    Uuid id;
    cr_assert_eq(doc_ensure_id(doc, len, &full, &full_len, &id), NOSQLITE_OK);
    cr_assert_eq(full_len, len);
    cr_assert(uuid_equals(&id, &mine));
    free(full);
    free(doc);

    doc_builder_init(&b);
    doc_builder_add_string(&b, "_id", "not-a-uuid");
    build(&b, &doc, &len);
    cr_assert_eq(doc_ensure_id(doc, len, &full, &full_len, &id), NOSQLITE_ERR_DOC_INVALID);
    free(doc);
}

Test(document, print_outputs_json_like_text)
{
    Uuid id;
    uuid_parse("123e4567-e89b-42d3-a456-426614174000", &id);
    DocBuilder b;
    doc_builder_init(&b);
    doc_builder_add_uuid(&b, "_id", &id);
    doc_builder_add_string(&b, "q", "say \"hi\"\n");
    doc_builder_add_int32(&b, "n", 5);
    doc_builder_add_bool(&b, "ok", true);
    doc_builder_add_null(&b, "z");
    uint8_t *doc;
    size_t len;
    build(&b, &doc, &len);

    char *text = NULL;
    size_t text_len = 0;
    FILE *mem = open_memstream(&text, &text_len);
    cr_assert_not_null(mem);
    doc_print(mem, doc, len);
    fclose(mem);
    cr_assert_str_eq(text,
        "{ \"_id\": \"123e4567-e89b-42d3-a456-426614174000\", \"q\": \"say \\\"hi\\\"\\n\", "
        "\"n\": 5, \"ok\": true, \"z\": null }");
    free(text);
    free(doc);
}
