#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bson/json.h"
#include "core/util/bytes.h"
#include "server/wire.h"

static BsonDoc parse(const char *json)
{
    size_t n = strlen(json);
    char *text = malloc(n + 1);
    cr_assert_not_null(text);
    for (size_t i = 0; i <= n; i++) {
        text[i] = json[i] == '\'' ? '"' : json[i];
    }
    BsonDoc d = {0};
    JsonError err;
    cr_assert_eq(json_to_bson(text, n, &d, &err), NOSQLITE_OK, "%s: %s", json, err.message);
    free(text);
    return d;
}

static void put32(Buf *b, uint32_t v)
{
    uint8_t x[4];
    put_u32(x, v);
    buf_append(b, x, 4);
}

/* Rewrites the length in the header after the message was edited. */
static void fix_length(Buf *b)
{
    put_u32(b->data, (uint32_t)b->len);
}

static int parse_msg(const Buf *b, WireRequest *req)
{
    NsError err;
    ns_error_clear(&err);
    return wire_parse(b->data, b->len, req, &err);
}

Test(wire, crc32c_matches_the_reference_vector)
{
    cr_assert_eq(wire_crc32c((const uint8_t *)"123456789", 9), 0xE3069283u);
    cr_assert_eq(wire_crc32c((const uint8_t *)"", 0), 0u);
}

Test(wire, op_msg_merges_document_sequences_into_the_command)
{
    BsonDoc body = parse("{'insert': 'c', '$db': 'loja'}");
    BsonDoc a = parse("{'a': 1}");
    BsonDoc b = parse("{'a': 2}");
    Buf docs, msg;
    buf_init(&docs);
    buf_init(&msg);
    buf_append(&docs, a.data, a.len);
    buf_append(&docs, b.data, b.len);
    cr_assert_eq(wire_build_msg(7, 0, body.data, body.len, "documents", docs.data, docs.len, &msg), NOSQLITE_OK);

    WireRequest req;
    cr_assert_eq(parse_msg(&msg, &req), NOSQLITE_OK);
    cr_assert_str_eq(req.db, "loja");
    cr_assert_eq(req.header.request_id, 7);
    cr_assert_not(req.more_to_come);
    char *text = bson_to_json_string(req.command.data, req.command.len, JSON_RELAXED);
    cr_assert_str_eq(text, "{\"insert\":\"c\",\"$db\":\"loja\",\"documents\":[{\"a\":1},{\"a\":2}]}");
    free(text);
    wire_request_free(&req);
    buf_free(&docs);
    buf_free(&msg);
    bson_doc_free(&a);
    bson_doc_free(&b);
    bson_doc_free(&body);
}

Test(wire, op_msg_checksum_and_flags)
{
    BsonDoc body = parse("{'ping': 1, '$db': 'admin'}");
    Buf msg;
    buf_init(&msg);
    cr_assert_eq(wire_build_msg(1, WIRE_MSG_CHECKSUM_PRESENT | WIRE_MSG_MORE_TO_COME, body.data, body.len, NULL, NULL,
                                0, &msg),
                 NOSQLITE_OK);
    WireRequest req;
    cr_assert_eq(parse_msg(&msg, &req), NOSQLITE_OK);
    cr_assert(req.more_to_come);
    wire_request_free(&req);

    msg.data[msg.len - 1] ^= 0xFF; /* corrupt the checksum */
    cr_assert_neq(parse_msg(&msg, &req), NOSQLITE_OK);
    wire_request_free(&req);

    /* Unknown required flag bits (bits 2..15) are rejected; optional ones are not. */
    cr_assert_eq(wire_build_msg(1, 1u << 4, body.data, body.len, NULL, NULL, 0, &msg), NOSQLITE_OK);
    cr_assert_neq(parse_msg(&msg, &req), NOSQLITE_OK);
    wire_request_free(&req);
    cr_assert_eq(wire_build_msg(1, WIRE_MSG_EXHAUST_ALLOWED, body.data, body.len, NULL, NULL, 0, &msg), NOSQLITE_OK);
    cr_assert_eq(parse_msg(&msg, &req), NOSQLITE_OK);
    wire_request_free(&req);
    buf_free(&msg);
    bson_doc_free(&body);
}

Test(wire, malformed_messages_are_rejected)
{
    BsonDoc body = parse("{'ping': 1, '$db': 'admin'}");
    BsonDoc no_db = parse("{'ping': 1}");
    Buf msg;
    buf_init(&msg);
    WireRequest req;

    /* length in the header does not match */
    cr_assert_eq(wire_build_msg(1, 0, body.data, body.len, NULL, NULL, 0, &msg), NOSQLITE_OK);
    put_u32(msg.data, (uint32_t)msg.len + 1);
    cr_assert_neq(parse_msg(&msg, &req), NOSQLITE_OK);
    wire_request_free(&req);

    /* truncated body document */
    cr_assert_eq(wire_build_msg(1, 0, body.data, body.len, NULL, NULL, 0, &msg), NOSQLITE_OK);
    msg.len -= 3;
    fix_length(&msg);
    cr_assert_neq(parse_msg(&msg, &req), NOSQLITE_OK);
    wire_request_free(&req);

    /* unknown section kind */
    cr_assert_eq(wire_build_msg(1, 0, body.data, body.len, NULL, NULL, 0, &msg), NOSQLITE_OK);
    buf_putc(&msg, 7);
    fix_length(&msg);
    cr_assert_neq(parse_msg(&msg, &req), NOSQLITE_OK);
    wire_request_free(&req);

    /* two body sections */
    cr_assert_eq(wire_build_msg(1, 0, body.data, body.len, NULL, NULL, 0, &msg), NOSQLITE_OK);
    buf_putc(&msg, 0);
    buf_append(&msg, body.data, body.len);
    fix_length(&msg);
    cr_assert_neq(parse_msg(&msg, &req), NOSQLITE_OK);
    wire_request_free(&req);

    /* no $db */
    cr_assert_eq(wire_build_msg(1, 0, no_db.data, no_db.len, NULL, NULL, 0, &msg), NOSQLITE_OK);
    cr_assert_neq(parse_msg(&msg, &req), NOSQLITE_OK);
    wire_request_free(&req);

    /* a sequence named like a body field */
    cr_assert_eq(wire_build_msg(1, 0, body.data, body.len, "ping", no_db.data, no_db.len, &msg), NOSQLITE_OK);
    cr_assert_neq(parse_msg(&msg, &req), NOSQLITE_OK);
    wire_request_free(&req);

    /* OP_COMPRESSED and legacy opcodes */
    cr_assert_eq(wire_build_msg(1, 0, body.data, body.len, NULL, NULL, 0, &msg), NOSQLITE_OK);
    put_u32(msg.data + 12, WIRE_OP_COMPRESSED);
    cr_assert_neq(parse_msg(&msg, &req), NOSQLITE_OK);
    wire_request_free(&req);
    put_u32(msg.data + 12, 2002); /* OP_INSERT */
    cr_assert_neq(parse_msg(&msg, &req), NOSQLITE_OK);
    wire_request_free(&req);

    /* shorter than a header */
    cr_assert_neq(wire_parse(msg.data, 10, &req, NULL), NOSQLITE_OK);
    wire_request_free(&req);

    buf_free(&msg);
    bson_doc_free(&body);
    bson_doc_free(&no_db);
}

Test(wire, op_query_commands_and_wrapping)
{
    BsonDoc hello = parse("{'isMaster': 1, 'helloOk': true}");
    Buf msg;
    buf_init(&msg);
    cr_assert_eq(wire_build_query(9, "admin", hello.data, hello.len, &msg), NOSQLITE_OK);
    WireRequest req;
    cr_assert_eq(parse_msg(&msg, &req), NOSQLITE_OK);
    cr_assert_str_eq(req.db, "admin");
    cr_assert_eq(req.header.opcode, WIRE_OP_QUERY);
    cr_assert_eq(req.command.len, hello.len);
    wire_request_free(&req);

    /* {$query: cmd, $readPreference: ...} is unwrapped */
    BsonDoc wrapped = parse("{'$query': {'count': 'c'}, '$readPreference': {'mode': 'primary'}}");
    cr_assert_eq(wire_build_query(10, "loja", wrapped.data, wrapped.len, &msg), NOSQLITE_OK);
    cr_assert_eq(parse_msg(&msg, &req), NOSQLITE_OK);
    char *text = bson_to_json_string(req.command.data, req.command.len, JSON_RELAXED);
    cr_assert_str_eq(text, "{\"count\":\"c\"}");
    free(text);
    wire_request_free(&req);

    /* ... but the "query" field of a count command is not a wrapper */
    BsonDoc count = parse("{'count': 'c', 'query': {'a': 1}}");
    cr_assert_eq(wire_build_query(11, "loja", count.data, count.len, &msg), NOSQLITE_OK);
    cr_assert_eq(parse_msg(&msg, &req), NOSQLITE_OK);
    cr_assert_eq(req.command.len, count.len);
    wire_request_free(&req);

    /* only <db>.$cmd */
    Buf bad;
    buf_init(&bad);
    put32(&bad, 0);
    put32(&bad, 1);
    put32(&bad, 0);
    put32(&bad, WIRE_OP_QUERY);
    put32(&bad, 0);
    buf_append(&bad, "loja.c", 7);
    put32(&bad, 0);
    put32(&bad, 1);
    buf_append(&bad, count.data, count.len);
    fix_length(&bad);
    cr_assert_neq(parse_msg(&bad, &req), NOSQLITE_OK);
    wire_request_free(&req);

    buf_free(&bad);
    buf_free(&msg);
    bson_doc_free(&count);
    bson_doc_free(&wrapped);
    bson_doc_free(&hello);
}

Test(wire, replies_use_the_request_format)
{
    BsonDoc doc = parse("{'ok': 1.0}");
    BsonDoc cmd = parse("{'ping': 1, '$db': 'admin'}");
    Buf msg, reply;
    buf_init(&msg);
    buf_init(&reply);
    WireRequest req;

    cr_assert_eq(wire_build_msg(42, 0, cmd.data, cmd.len, NULL, NULL, 0, &msg), NOSQLITE_OK);
    cr_assert_eq(parse_msg(&msg, &req), NOSQLITE_OK);
    cr_assert_eq(wire_build_reply(&req, 5, doc.data, doc.len, &reply), NOSQLITE_OK);
    WireHeader h;
    wire_read_header(reply.data, &h);
    cr_assert_eq(h.length, (int32_t)reply.len);
    cr_assert_eq(h.request_id, 5);
    cr_assert_eq(h.response_to, 42);
    cr_assert_eq(h.opcode, WIRE_OP_MSG);
    cr_assert_eq(get_u32(reply.data + 16), 0u);
    cr_assert_eq(reply.data[20], 0);
    cr_assert_eq(memcmp(reply.data + 21, doc.data, doc.len), 0);
    wire_request_free(&req);

    cr_assert_eq(wire_build_query(43, "admin", cmd.data, cmd.len, &msg), NOSQLITE_OK);
    cr_assert_eq(parse_msg(&msg, &req), NOSQLITE_OK);
    cr_assert_eq(wire_build_reply(&req, 6, doc.data, doc.len, &reply), NOSQLITE_OK);
    wire_read_header(reply.data, &h);
    cr_assert_eq(h.opcode, WIRE_OP_REPLY);
    cr_assert_eq(h.response_to, 43);
    cr_assert_eq(get_u32(reply.data + 32), 1u); /* numberReturned */
    cr_assert_eq(memcmp(reply.data + 36, doc.data, doc.len), 0);
    wire_request_free(&req);

    buf_free(&msg);
    buf_free(&reply);
    bson_doc_free(&cmd);
    bson_doc_free(&doc);
}
