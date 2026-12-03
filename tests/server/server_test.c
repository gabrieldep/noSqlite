#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bson/json.h"
#include "core/util/bytes.h"
#include "platform/platform.h"
#include "server/server.h"
#include "server/wire.h"

/*
 * The server without sockets: messages go through server_handle_message
 * exactly as they would arrive from a connection.
 */

#define DATA_DIR "test_server_data"

static Server *srv;
static Connection *conn;
static int32_t request_id = 100;

static int remove_entry(const char *name, void *ctx)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", (const char *)ctx, name);
    remove(path);
    return 0;
}

static void clean_dir(void)
{
    plat_list_dir(DATA_DIR, remove_entry, (void *)DATA_DIR);
    remove(DATA_DIR);
}

static void start(int cursor_timeout_s)
{
    clean_dir();
    ServerConfig cfg;
    server_config_defaults(&cfg);
    cfg.data_dir = DATA_DIR;
    cfg.no_listen = true;
    if (cursor_timeout_s > 0) {
        cfg.cursor_timeout_s = cursor_timeout_s;
    }
    char err[256];
    cr_assert_eq(server_create(&cfg, &srv, err, sizeof(err)), NOSQLITE_OK, "%s", err);
    conn = server_test_connection(srv);
    cr_assert_not_null(conn);
}

static void setup(void)
{
    start(0);
}

static void teardown(void)
{
    server_test_connection_free(conn);
    server_destroy(srv);
    clean_dir();
}

TestSuite(server, .init = setup, .fini = teardown);

/* ---- helpers ------------------------------------------------------------------ */

/* JSON with single quotes (easier to write in C) to BSON. */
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

static BsonDoc with_db(const uint8_t *cmd, size_t len, const char *db)
{
    BsonBuilder b;
    bson_builder_init(&b);
    BsonIter it;
    bson_iter_init(&it, cmd, len);
    while (bson_iter_next(&it)) {
        bson_append_iter(&b, &it);
    }
    bson_append_string(&b, "$db", db);
    BsonDoc out = {0};
    cr_assert_eq(bson_builder_finish(&b, &out), NOSQLITE_OK);
    bson_builder_free(&b);
    return out;
}

static BsonDoc reply_body(const Buf *reply, int32_t request)
{
    cr_assert_geq(reply->len, (size_t)(21 + 5));
    WireHeader h;
    wire_read_header(reply->data, &h);
    cr_assert_eq(h.length, (int32_t)reply->len);
    cr_assert_eq(h.response_to, request);
    cr_assert_eq(h.opcode, WIRE_OP_MSG);
    cr_assert_eq(get_u32(reply->data + 16), 0u);
    cr_assert_eq(reply->data[20], 0);
    BsonDoc d = {0};
    cr_assert_eq(bson_doc_copy(&d, reply->data + 21, reply->len - 21), NOSQLITE_OK);
    cr_assert_eq(bson_validate(d.data, d.len, BSON_MAX_BUILD_SIZE), NOSQLITE_OK);
    return d;
}

/* Sends a command document and returns the reply document. */
static BsonDoc run_doc(const char *db, const uint8_t *cmd, size_t len)
{
    BsonDoc full = with_db(cmd, len, db);
    Buf msg, reply;
    buf_init(&msg);
    buf_init(&reply);
    int32_t id = ++request_id;
    cr_assert_eq(wire_build_msg(id, 0, full.data, full.len, NULL, NULL, 0, &msg), NOSQLITE_OK);
    cr_assert_eq(server_handle_message(srv, conn, msg.data, msg.len, &reply), NOSQLITE_OK);
    BsonDoc out = reply_body(&reply, id);
    buf_free(&msg);
    buf_free(&reply);
    bson_doc_free(&full);
    return out;
}

static BsonDoc run(const char *db, const char *json)
{
    BsonDoc cmd = parse(json);
    BsonDoc out = run_doc(db, cmd.data, cmd.len);
    bson_doc_free(&cmd);
    return out;
}

static char *text_of(const BsonDoc *d)
{
    return bson_to_json_string(d->data, d->len, JSON_RELAXED);
}

static double num(const BsonDoc *d, const char *path)
{
    BsonValue v;
    cr_assert(bson_find_path(d->data, d->len, path, &v), "no %s in %s", path, text_of(d));
    cr_assert(bson_is_number(&v) || v.type == BSON_TYPE_BOOL, "%s is not a number in %s", path, text_of(d));
    return v.type == BSON_TYPE_BOOL ? (v.v.boolean ? 1.0 : 0.0) : bson_as_double(&v);
}

static int64_t int_at(const BsonDoc *d, const char *path)
{
    BsonValue v;
    cr_assert(bson_find_path(d->data, d->len, path, &v), "no %s in %s", path, text_of(d));
    int64_t x = 0;
    cr_assert(bson_as_int64(&v, &x), "%s is not an integer in %s", path, text_of(d));
    return x;
}

static const char *str_at(const BsonDoc *d, const char *path)
{
    BsonValue v;
    cr_assert(bson_find_path(d->data, d->len, path, &v), "no %s in %s", path, text_of(d));
    cr_assert_eq(v.type, BSON_TYPE_STRING, "%s is not a string in %s", path, text_of(d));
    return v.v.str.data;
}

static bool has(const BsonDoc *d, const char *path)
{
    BsonValue v;
    return bson_find_path(d->data, d->len, path, &v);
}

static uint32_t count_at(const BsonDoc *d, const char *path)
{
    BsonValue v;
    cr_assert(bson_find_path(d->data, d->len, path, &v), "no %s in %s", path, text_of(d));
    cr_assert(v.type == BSON_TYPE_ARRAY || v.type == BSON_TYPE_DOCUMENT);
    return bson_count_keys(v.v.doc.data, v.v.doc.len);
}

static void assert_ok(const BsonDoc *d)
{
    cr_assert_eq(num(d, "ok"), 1.0, "%s", text_of(d));
}

static void assert_code(const BsonDoc *d, int code)
{
    cr_assert_eq(num(d, "ok"), 0.0, "expected error %d: %s", code, text_of(d));
    cr_assert_eq(int_at(d, "code"), code, "%s", text_of(d));
    cr_assert(has(d, "errmsg") && has(d, "codeName"), "%s", text_of(d));
}

static void ok(const char *db, const char *json)
{
    BsonDoc r = run(db, json);
    assert_ok(&r);
    bson_doc_free(&r);
}

static void fails(const char *db, const char *json, int code)
{
    BsonDoc r = run(db, json);
    assert_code(&r, code);
    bson_doc_free(&r);
}

static BsonDoc get_more(const char *db, const char *coll, int64_t id, int32_t batch)
{
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_int64(&b, "getMore", id);
    bson_append_string(&b, "collection", coll);
    if (batch > 0) {
        bson_append_int32(&b, "batchSize", batch);
    }
    BsonDoc cmd = {0};
    cr_assert_eq(bson_builder_finish(&b, &cmd), NOSQLITE_OK);
    bson_builder_free(&b);
    BsonDoc r = run_doc(db, cmd.data, cmd.len);
    bson_doc_free(&cmd);
    return r;
}

static void insert_numbers(const char *coll, int from, int to)
{
    Buf json;
    buf_init(&json);
    buf_printf(&json, "{'insert': '%s', 'documents': [", coll);
    for (int i = from; i < to; i++) {
        buf_printf(&json, "%s{'_id': %d, 'n': %d, 'par': %s}", i > from ? "," : "", i, i, i % 2 == 0 ? "true" : "false");
    }
    buf_puts(&json, "]}");
    BsonDoc r = run("loja", buf_cstr(&json));
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "n"), to - from);
    bson_doc_free(&r);
    buf_free(&json);
}

/* ---- handshake -------------------------------------------------------------- */

Test(server, legacy_op_query_handshake_gets_an_op_reply)
{
    BsonDoc hello = parse("{'isMaster': 1, 'helloOk': true, 'client': {'driver': {'name': 'test', 'version': '1'}}}");
    Buf msg, reply;
    buf_init(&msg);
    buf_init(&reply);
    cr_assert_eq(wire_build_query(77, "admin", hello.data, hello.len, &msg), NOSQLITE_OK);
    cr_assert_eq(server_handle_message(srv, conn, msg.data, msg.len, &reply), NOSQLITE_OK);
    WireHeader h;
    wire_read_header(reply.data, &h);
    cr_assert_eq(h.opcode, WIRE_OP_REPLY);
    cr_assert_eq(h.response_to, 77);
    cr_assert_eq(get_u32(reply.data + 32), 1u);
    BsonDoc r = {0};
    cr_assert_eq(bson_doc_copy(&r, reply.data + 36, reply.len - 36), NOSQLITE_OK);
    assert_ok(&r);
    cr_assert_eq(num(&r, "ismaster"), 1.0);
    cr_assert_eq(num(&r, "helloOk"), 1.0);
    cr_assert_eq(int_at(&r, "maxWireVersion"), 17);
    cr_assert_eq(int_at(&r, "minWireVersion"), 0);
    cr_assert_eq(int_at(&r, "maxBsonObjectSize"), 16777216);
    cr_assert_eq(int_at(&r, "maxMessageSizeBytes"), 48000000);
    cr_assert_eq(int_at(&r, "maxWriteBatchSize"), 100000);
    cr_assert_eq(int_at(&r, "logicalSessionTimeoutMinutes"), 30);
    /* standalone: no replica set name, no streaming monitoring, no compression */
    cr_assert_not(has(&r, "setName"));
    cr_assert_not(has(&r, "topologyVersion"));
    cr_assert_not(has(&r, "compression"));
    bson_doc_free(&r);
    bson_doc_free(&hello);
    buf_free(&msg);
    buf_free(&reply);
}

Test(server, hello_and_diagnostics)
{
    BsonDoc r = run("admin", "{'hello': 1}");
    assert_ok(&r);
    cr_assert_eq(num(&r, "isWritablePrimary"), 1.0);
    cr_assert_neq(int_at(&r, "connectionId"), 0);
    bson_doc_free(&r);

    r = run("admin", "{'buildInfo': 1}");
    assert_ok(&r);
    cr_assert_str_eq(str_at(&r, "version"), "6.0.0");
    cr_assert_eq(int_at(&r, "versionArray.0"), 6);
    bson_doc_free(&r);

    r = run("admin", "{'getParameter': 1, 'featureCompatibilityVersion': 1}");
    assert_ok(&r);
    cr_assert_str_eq(str_at(&r, "featureCompatibilityVersion.version"), "6.0");
    bson_doc_free(&r);

    r = run("admin", "{'connectionStatus': 1, 'showPrivileges': true}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "authInfo.authenticatedUsers"), 0u);
    bson_doc_free(&r);

    r = run("admin", "{'getLog': 'startupWarnings'}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "log"), 0u);
    bson_doc_free(&r);

    ok("admin", "{'ping': 1}");
    ok("test", "{'ping': 1}");
    ok("admin", "{'hostInfo': 1}");
    ok("admin", "{'whatsmyuri': 1}");
    ok("admin", "{'getCmdLineOpts': 1}");
    ok("admin", "{'serverStatus': 1}");
    ok("admin", "{'endSessions': [{'id': 1}]}");
}

Test(server, unknown_and_misplaced_commands)
{
    BsonDoc r = run("admin", "{'frobnicate': 1}");
    assert_code(&r, 59);
    cr_assert_str_eq(str_at(&r, "codeName"), "CommandNotFound");
    cr_assert_str_eq(str_at(&r, "errmsg"), "no such command: 'frobnicate'");
    bson_doc_free(&r);
    fails("admin", "{'atlasVersion': 1}", 59);
    fails("loja", "{'listDatabases': 1}", 13);
    fails("loja", "{'getCmdLineOpts': 1}", 13);
    fails("admin", "{'replSetGetStatus': 1}", 76);
    fails("loja", "{'explain': {'find': 'c'}}", 238);
    fails("admin", "{'getParameter': 'foo'}", 72);
    ok("admin", "{'top': 1}");
}

Test(server, transactions_and_authentication_are_refused)
{
    fails("loja", "{'find': 'c', 'startTransaction': true, 'autocommit': false, 'txnNumber': 1}", 20);
    fails("loja", "{'insert': 'c', 'documents': [{'a': 1}], 'autocommit': false, 'txnNumber': 1}", 20);
    fails("admin", "{'commitTransaction': 1}", 20);
    fails("admin", "{'abortTransaction': 1}", 20);
    fails("admin", "{'saslStart': 1, 'mechanism': 'SCRAM-SHA-256', 'payload': ''}", 18);
    /* txnNumber alone (retryable writes) is ignored */
    ok("loja", "{'insert': 'c', 'documents': [{'a': 1}], 'txnNumber': 1}");
    BsonDoc r = run("loja", "{'count': 'c'}");
    cr_assert_eq(int_at(&r, "n"), 1);
    bson_doc_free(&r);
}

/* ---- CRUD -------------------------------------------------------------------- */

Test(server, crud_round_trip)
{
    BsonDoc r = run("loja", "{'insert': 'itens', 'documents': [{'_id': 1, 'nome': 'caneta', 'preco': 2.5},"
                            "{'_id': 2, 'nome': 'lapis', 'preco': 1}, {'nome': 'borracha', 'preco': 3}]}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "n"), 3);
    cr_assert_not(has(&r, "writeErrors"));
    bson_doc_free(&r);

    r = run("loja", "{'find': 'itens', 'filter': {'preco': {'$gt': 2}}, 'sort': {'preco': -1}, "
                    "'projection': {'_id': 0, 'nome': 1}}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 2u);
    cr_assert_str_eq(str_at(&r, "cursor.firstBatch.0.nome"), "borracha");
    cr_assert_not(has(&r, "cursor.firstBatch.0._id"));
    cr_assert_eq(int_at(&r, "cursor.id"), 0);
    cr_assert_str_eq(str_at(&r, "cursor.ns"), "loja.itens");
    bson_doc_free(&r);

    r = run("loja", "{'update': 'itens', 'updates': [{'q': {'_id': 2}, 'u': {'$inc': {'preco': 1}}},"
                    "{'q': {'nome': 'regua'}, 'u': {'$set': {'preco': 4}}, 'upsert': true}]}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "n"), 2);
    cr_assert_eq(int_at(&r, "nModified"), 1);
    cr_assert_eq(count_at(&r, "upserted"), 1u);
    cr_assert_eq(int_at(&r, "upserted.0.index"), 1);
    cr_assert(has(&r, "upserted.0._id"));
    bson_doc_free(&r);

    r = run("loja", "{'delete': 'itens', 'deletes': [{'q': {'preco': {'$lt': 3}}, 'limit': 0}]}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "n"), 2); /* caneta (2.5) and lapis (2) */
    bson_doc_free(&r);

    r = run("loja", "{'count': 'itens', 'query': {}}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "n"), 2);
    bson_doc_free(&r);

    r = run("loja", "{'distinct': 'itens', 'key': 'preco'}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "values"), 2u);
    bson_doc_free(&r);

    /* a collection that does not exist reads as empty and is not created */
    r = run("loja", "{'find': 'nada', 'filter': {}}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 0u);
    cr_assert_eq(int_at(&r, "cursor.id"), 0);
    bson_doc_free(&r);
    r = run("loja", "{'listCollections': 1, 'nameOnly': true}");
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 1u);
    bson_doc_free(&r);
}

Test(server, find_and_modify)
{
    insert_numbers("c", 0, 3);
    BsonDoc r = run("loja", "{'findAndModify': 'c', 'query': {'n': 1}, 'update': {'$set': {'x': 1}}, 'new': true}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "lastErrorObject.n"), 1);
    cr_assert_eq(num(&r, "lastErrorObject.updatedExisting"), 1.0);
    cr_assert_eq(int_at(&r, "value.x"), 1);
    bson_doc_free(&r);

    r = run("loja", "{'findAndModify': 'c', 'query': {'n': 99}, 'update': {'$set': {'x': 2}}, 'upsert': true, "
                    "'new': true}");
    assert_ok(&r);
    cr_assert_eq(num(&r, "lastErrorObject.updatedExisting"), 0.0);
    cr_assert(has(&r, "lastErrorObject.upserted"));
    cr_assert_eq(int_at(&r, "value.n"), 99);
    bson_doc_free(&r);

    r = run("loja", "{'findAndModify': 'c', 'query': {'n': 0}, 'remove': true}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "lastErrorObject.n"), 1);
    cr_assert_eq(int_at(&r, "value._id"), 0);
    bson_doc_free(&r);

    r = run("loja", "{'findAndModify': 'c', 'query': {'n': 12345}, 'remove': true}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "lastErrorObject.n"), 0);
    BsonValue v;
    cr_assert(bson_find(r.data, r.len, "value", &v) && v.type == BSON_TYPE_NULL);
    bson_doc_free(&r);

    fails("loja", "{'findAndModify': 'c', 'query': {}}", 9);
    fails("loja", "{'findAndModify': 'c', 'query': {}, 'update': [{'$set': {'a': 1}}]}", 238);
}

Test(server, write_errors_ordered_and_unordered)
{
    BsonDoc r = run("loja", "{'insert': 'c', 'documents': [{'_id': 1}, {'_id': 1}, {'_id': 2}]}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "n"), 1);
    cr_assert_eq(count_at(&r, "writeErrors"), 1u);
    cr_assert_eq(int_at(&r, "writeErrors.0.index"), 1);
    cr_assert_eq(int_at(&r, "writeErrors.0.code"), 11000);
    cr_assert_eq(int_at(&r, "writeErrors.0.keyPattern._id"), 1);
    cr_assert_eq(int_at(&r, "writeErrors.0.keyValue._id"), 1);
    cr_assert(strstr(str_at(&r, "writeErrors.0.errmsg"), "E11000 duplicate key error collection: loja.c") != NULL);
    bson_doc_free(&r);

    r = run("loja", "{'insert': 'c', 'documents': [{'_id': 1}, {'_id': 3}, {'_id': [1]}, {'_id': 4}], 'ordered': false}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "n"), 2);
    cr_assert_eq(count_at(&r, "writeErrors"), 2u);
    cr_assert_eq(int_at(&r, "writeErrors.0.index"), 0);
    cr_assert_eq(int_at(&r, "writeErrors.1.index"), 2);
    cr_assert_eq(int_at(&r, "writeErrors.1.code"), 53);
    bson_doc_free(&r);

    /* statement errors in updates become writeErrors too */
    r = run("loja", "{'update': 'c', 'updates': [{'q': {'_id': 3}, 'u': {'$set': {'_id': 9}}}]}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "writeErrors.0.code"), 66);
    bson_doc_free(&r);

    /* a malformed batch fails as a whole and writes nothing */
    fails("loja", "{'insert': 'c', 'documents': [{'_id': 10}, 5]}", 14);
    fails("loja", "{'insert': 'c', 'documents': []}", 16);
    fails("loja", "{'insert': 'c'}", 40414);
    fails("loja", "{'update': 'c', 'updates': [{'q': {}, 'u': [{'$set': {'a': 1}}]}]}", 238);
    fails("loja", "{'update': 'c', 'updates': [{'q': {}, 'u': {'$set': {'a.$[x]': 1}}, 'arrayFilters': [{'x': 1}]}]}", 238);
    fails("loja", "{'delete': 'c', 'deletes': [{'q': {}}]}", 40414);
    fails("loja", "{'delete': 'c', 'deletes': [{'q': {}, 'limit': 5}]}", 9);
    r = run("loja", "{'count': 'c'}");
    cr_assert_eq(int_at(&r, "n"), 3); /* _id 1, 3 and 4 */
    bson_doc_free(&r);
}

Test(server, more_to_come_gets_no_reply)
{
    BsonDoc cmd = parse("{'insert': 'c', 'documents': [{'_id': 1}], '$db': 'loja'}");
    Buf msg, reply;
    buf_init(&msg);
    buf_init(&reply);
    cr_assert_eq(wire_build_msg(5, WIRE_MSG_MORE_TO_COME, cmd.data, cmd.len, NULL, NULL, 0, &msg), NOSQLITE_OK);
    cr_assert_eq(server_handle_message(srv, conn, msg.data, msg.len, &reply), NOSQLITE_OK);
    cr_assert_eq(reply.len, 0u);
    buf_free(&msg);
    buf_free(&reply);
    bson_doc_free(&cmd);
    BsonDoc r = run("loja", "{'count': 'c'}");
    cr_assert_eq(int_at(&r, "n"), 1);
    bson_doc_free(&r);
}

Test(server, document_sequences_and_checksums)
{
    BsonDoc body = parse("{'insert': 'c', '$db': 'loja'}");
    BsonDoc a = parse("{'_id': 1}");
    BsonDoc b = parse("{'_id': 2}");
    Buf docs, msg, reply;
    buf_init(&docs);
    buf_init(&msg);
    buf_init(&reply);
    buf_append(&docs, a.data, a.len);
    buf_append(&docs, b.data, b.len);
    cr_assert_eq(wire_build_msg(8, WIRE_MSG_CHECKSUM_PRESENT, body.data, body.len, "documents", docs.data, docs.len, &msg),
                 NOSQLITE_OK);
    cr_assert_eq(server_handle_message(srv, conn, msg.data, msg.len, &reply), NOSQLITE_OK);
    BsonDoc r = reply_body(&reply, 8);
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "n"), 2);
    bson_doc_free(&r);

    /* a malformed message closes the connection (error, no reply) */
    msg.data[msg.len - 1] ^= 1;
    cr_assert_neq(server_handle_message(srv, conn, msg.data, msg.len, &reply), NOSQLITE_OK);
    cr_assert_eq(reply.len, 0u);

    buf_free(&docs);
    buf_free(&msg);
    buf_free(&reply);
    bson_doc_free(&a);
    bson_doc_free(&b);
    bson_doc_free(&body);
}

/* ---- cursors ------------------------------------------------------------------- */

Test(server, batches_and_get_more)
{
    insert_numbers("c", 0, 250);
    BsonDoc r = run("loja", "{'find': 'c', 'filter': {}, 'sort': {'n': 1}, 'batchSize': 100}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 100u);
    int64_t id = int_at(&r, "cursor.id");
    cr_assert_gt(id, 0);
    bson_doc_free(&r);

    r = get_more("loja", "c", id, 100);
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursor.nextBatch"), 100u);
    cr_assert_eq(int_at(&r, "cursor.nextBatch.0.n"), 100);
    cr_assert_eq(int_at(&r, "cursor.id"), id);
    bson_doc_free(&r);

    /* documents deleted after the find are skipped */
    ok("loja", "{'delete': 'c', 'deletes': [{'q': {'n': {'$gte': 240}}, 'limit': 0}]}");
    r = get_more("loja", "c", id, 0);
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursor.nextBatch"), 40u);
    cr_assert_eq(int_at(&r, "cursor.id"), 0);
    bson_doc_free(&r);

    r = get_more("loja", "c", id, 0);
    assert_code(&r, 43);
    bson_doc_free(&r);

    /* the default first batch is 101 documents */
    r = run("loja", "{'find': 'c'}");
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 101u);
    id = int_at(&r, "cursor.id");
    bson_doc_free(&r);
    /* getMore on another namespace is refused */
    r = get_more("loja", "outra", id, 0);
    assert_code(&r, 13);
    bson_doc_free(&r);
    /* killCursors */
    char json[200];
    snprintf(json, sizeof(json), "{'killCursors': 'c', 'cursors': [{'$numberLong': '%lld'}, 12345]}", (long long)id);
    r = run("loja", json);
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursorsKilled"), 1u);
    cr_assert_eq(count_at(&r, "cursorsNotFound"), 1u);
    bson_doc_free(&r);
    r = get_more("loja", "c", id, 0);
    assert_code(&r, 43);
    bson_doc_free(&r);

    /* limit, skip and singleBatch */
    r = run("loja", "{'find': 'c', 'sort': {'n': -1}, 'skip': 5, 'limit': 3}");
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 3u);
    cr_assert_eq(int_at(&r, "cursor.firstBatch.0.n"), 234);
    cr_assert_eq(int_at(&r, "cursor.id"), 0);
    bson_doc_free(&r);
    r = run("loja", "{'find': 'c', 'batchSize': 10, 'singleBatch': true}");
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 10u);
    cr_assert_eq(int_at(&r, "cursor.id"), 0);
    bson_doc_free(&r);
    /* batchSize 0 opens the cursor without documents */
    r = run("loja", "{'find': 'c', 'batchSize': 0}");
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 0u);
    id = int_at(&r, "cursor.id");
    cr_assert_neq(id, 0);
    bson_doc_free(&r);
    r = get_more("loja", "c", id, 0);
    cr_assert_eq(count_at(&r, "cursor.nextBatch"), 240u);
    bson_doc_free(&r);

    fails("loja", "{'find': 'c', 'skip': -1}", 51024);
    fails("loja", "{'find': 'c', 'filter': 5}", 14);
    fails("loja", "{'find': 'c', 'filter': {'$where': 'true'}}", 238);
    fails("loja", "{'find': 'c', 'collation': {'locale': 'pt'}}", 238);
    fails("loja", "{'find': 'c', 'tailable': true}", 2);
    ok("loja", "{'find': 'c', 'collation': {'locale': 'simple'}}");
}

Test(server, cursors_expire)
{
    server_test_connection_free(conn);
    server_destroy(srv);
    start(1);
    insert_numbers("c", 0, 20);
    BsonDoc r = run("loja", "{'find': 'c', 'batchSize': 5}");
    int64_t id = int_at(&r, "cursor.id");
    bson_doc_free(&r);
    plat_sleep_ms(1300);
    r = get_more("loja", "c", id, 0);
    assert_code(&r, 43);
    cr_assert(strstr(str_at(&r, "errmsg"), "not found") != NULL);
    bson_doc_free(&r);
}

/* ---- administration ----------------------------------------------------------- */

Test(server, databases_and_collections)
{
    ok("loja", "{'create': 'clientes'}");
    fails("loja", "{'create': 'clientes'}", 48);
    fails("loja", "{'create': 'x', 'capped': true, 'size': 1000}", 115);
    fails("loja", "{'create': 'system.x'}", 73);
    fails("loja", "{'create': 'a$b'}", 73);
    insert_numbers("vendas", 0, 3);

    BsonDoc r = run("admin", "{'listDatabases': 1}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "databases"), 1u);
    cr_assert_str_eq(str_at(&r, "databases.0.name"), "loja");
    cr_assert_gt(int_at(&r, "databases.0.sizeOnDisk"), 0);
    bson_doc_free(&r);
    r = run("admin", "{'listDatabases': 1, 'nameOnly': true, 'filter': {'name': 'outra'}}");
    cr_assert_eq(count_at(&r, "databases"), 0u);
    bson_doc_free(&r);

    r = run("loja", "{'listCollections': 1, 'filter': {'name': 'vendas'}}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 1u);
    cr_assert_str_eq(str_at(&r, "cursor.firstBatch.0.type"), "collection");
    cr_assert(has(&r, "cursor.firstBatch.0.info.uuid"));
    cr_assert_str_eq(str_at(&r, "cursor.firstBatch.0.idIndex.name"), "_id_");
    cr_assert_str_eq(str_at(&r, "cursor.ns"), "loja.$cmd.listCollections");
    bson_doc_free(&r);

    r = run("loja", "{'collStats': 'vendas'}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "count"), 3);
    cr_assert_eq(int_at(&r, "nindexes"), 1);
    bson_doc_free(&r);
    fails("loja", "{'collStats': 'nada'}", 26);

    r = run("loja", "{'dbStats': 1}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "collections"), 2);
    cr_assert_eq(int_at(&r, "objects"), 3);
    bson_doc_free(&r);

    r = run("loja", "{'drop': 'vendas'}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "nIndexesWas"), 1);
    bson_doc_free(&r);
    fails("loja", "{'drop': 'vendas'}", 26);

    r = run("loja", "{'dropDatabase': 1}");
    assert_ok(&r);
    cr_assert_str_eq(str_at(&r, "dropped"), "loja");
    bson_doc_free(&r);
    r = run("admin", "{'listDatabases': 1}");
    cr_assert_eq(count_at(&r, "databases"), 0u);
    bson_doc_free(&r);
    /* dropping a database that does not exist is fine */
    ok("nada", "{'dropDatabase': 1}");
}

Test(server, database_names_differing_in_case_are_refused)
{
    ok("Vendas", "{'insert': 'c', 'documents': [{}]}");
    fails("vendas", "{'insert': 'c', 'documents': [{}]}", 13297);
    fails("bad.name", "{'insert': 'c', 'documents': [{}]}", 73);
}

/* ---- indexes ------------------------------------------------------------------ */

Test(server, index_commands)
{
    insert_numbers("c", 0, 10);
    BsonDoc r = run("loja", "{'createIndexes': 'c', 'indexes': [{'key': {'n': 1}, 'name': 'n_1', 'unique': true}]}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "numIndexesBefore"), 1);
    cr_assert_eq(int_at(&r, "numIndexesAfter"), 2);
    cr_assert_eq(num(&r, "createdCollectionAutomatically"), 0.0);
    bson_doc_free(&r);

    r = run("loja", "{'createIndexes': 'c', 'indexes': [{'key': {'n': 1}, 'name': 'n_1', 'unique': true}]}");
    assert_ok(&r);
    cr_assert_str_eq(str_at(&r, "note"), "all indexes already exist");
    bson_doc_free(&r);

    r = run("loja", "{'createIndexes': 'novo', 'indexes': [{'key': {'a': -1, 'b': 1}}]}");
    assert_ok(&r);
    cr_assert_eq(num(&r, "createdCollectionAutomatically"), 1.0);
    bson_doc_free(&r);

    r = run("loja", "{'listIndexes': 'c'}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 2u);
    cr_assert_str_eq(str_at(&r, "cursor.firstBatch.0.name"), "_id_");
    cr_assert_str_eq(str_at(&r, "cursor.firstBatch.1.name"), "n_1");
    cr_assert_eq(num(&r, "cursor.firstBatch.1.unique"), 1.0);
    cr_assert_eq(int_at(&r, "cursor.firstBatch.1.v"), 2);
    bson_doc_free(&r);
    r = run("loja", "{'listIndexes': 'novo'}");
    cr_assert_str_eq(str_at(&r, "cursor.firstBatch.1.name"), "a_-1_b_1");
    bson_doc_free(&r);
    fails("loja", "{'listIndexes': 'nada'}", 26);

    r = run("loja", "{'insert': 'c', 'documents': [{'n': 3}]}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "n"), 0);
    cr_assert_eq(int_at(&r, "writeErrors.0.code"), 11000);
    cr_assert_eq(int_at(&r, "writeErrors.0.keyPattern.n"), 1);
    cr_assert_eq(int_at(&r, "writeErrors.0.keyValue.n"), 3);
    bson_doc_free(&r);

    /* the index is used */
    r = run("loja", "{'find': 'c', 'filter': {'n': 7}, 'hint': 'n_1'}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 1u);
    bson_doc_free(&r);
    fails("loja", "{'find': 'c', 'hint': 'nao_existe'}", 2);

    fails("loja", "{'createIndexes': 'c', 'indexes': [{'key': {'t': 1}, 'name': 't', 'expireAfterSeconds': 60}]}", 238);
    fails("loja", "{'createIndexes': 'c', 'indexes': [{'key': {'t': 'text'}, 'name': 't'}]}", 67);
    fails("loja", "{'createIndexes': 'c', 'indexes': [{'key': {'t': 1}, 'name': 't', 'bogus': 1}]}", 197);
    fails("loja", "{'createIndexes': 'c', 'indexes': []}", 2);

    fails("loja", "{'dropIndexes': 'c', 'index': '_id_'}", 72);
    fails("loja", "{'dropIndexes': 'c', 'index': {'_id': 1}}", 72);
    fails("loja", "{'dropIndexes': 'c', 'index': 'nao_existe'}", 27);
    fails("loja", "{'dropIndexes': 'c', 'index': {'z': 1}}", 27);
    r = run("loja", "{'dropIndexes': 'c', 'index': {'n': 1}}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "nIndexesWas"), 2);
    bson_doc_free(&r);
    r = run("loja", "{'dropIndexes': 'novo', 'index': '*'}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "nIndexesWas"), 2);
    bson_doc_free(&r);
    r = run("loja", "{'listIndexes': 'novo'}");
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 1u);
    bson_doc_free(&r);
}

/* ---- aggregation ---------------------------------------------------------------- */

Test(server, aggregate)
{
    insert_numbers("c", 0, 30);
    BsonDoc r = run("loja", "{'aggregate': 'c', 'pipeline': [{'$match': {'par': true}}, "
                            "{'$group': {'_id': 1, 'n': {'$sum': 1}}}], 'cursor': {}}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "cursor.firstBatch.0.n"), 15);
    cr_assert_str_eq(str_at(&r, "cursor.ns"), "loja.c");
    bson_doc_free(&r);

    r = run("loja", "{'aggregate': 'c', 'pipeline': [{'$sample': {'size': 4}}], 'cursor': {}}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 4u);
    bson_doc_free(&r);

    r = run("loja", "{'aggregate': 'c', 'pipeline': [{'$collStats': {'count': {}, 'storageStats': {}}}], 'cursor': {}}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "cursor.firstBatch.0.count"), 30);
    bson_doc_free(&r);

    r = run("loja", "{'aggregate': 'c', 'pipeline': [{'$indexStats': {}}], 'cursor': {}}");
    assert_ok(&r);
    cr_assert_str_eq(str_at(&r, "cursor.firstBatch.0.name"), "_id_");
    bson_doc_free(&r);

    /* results larger than a batch continue with getMore */
    r = run("loja", "{'aggregate': 'c', 'pipeline': [{'$sort': {'n': -1}}], 'cursor': {'batchSize': 20}}");
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 20u);
    int64_t id = int_at(&r, "cursor.id");
    bson_doc_free(&r);
    r = get_more("loja", "c", id, 0);
    cr_assert_eq(count_at(&r, "cursor.nextBatch"), 10u);
    cr_assert_eq(int_at(&r, "cursor.nextBatch.9.n"), 0);
    cr_assert_eq(int_at(&r, "cursor.id"), 0);
    bson_doc_free(&r);

    /* a collection that does not exist yields nothing */
    r = run("loja", "{'aggregate': 'nada', 'pipeline': [{'$match': {}}], 'cursor': {}}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 0u);
    bson_doc_free(&r);

    fails("loja", "{'aggregate': 'c', 'pipeline': [{'$lookup': {'from': 'x'}}], 'cursor': {}}", 40324);
    fails("loja", "{'aggregate': 'c', 'pipeline': []}", 9);
    fails("loja", "{'aggregate': 'c', 'pipeline': [], 'cursor': {}, 'explain': true}", 238);
    fails("loja", "{'aggregate': 1, 'pipeline': [{'$match': {}}], 'cursor': {}}", 73);
    fails("admin", "{'aggregate': 1, 'pipeline': [{'$listLocalSessions': {}}], 'cursor': {}}", 40324);

    /* $currentOp reports no operations; the rest of the pipeline still runs
     * (this is what Compass sends for in-progress index builds) */
    r = run("admin", "{'aggregate': 1, 'pipeline': [{'$currentOp': {'allUsers': true, 'localOps': false}},"
                     "{'$match': {'ns': 'loja.c', 'active': true, 'command.createIndexes': {'$exists': true}}},"
                     "{'$sort': {'command.indexes.name': 1, 'secs_running': -1}}, {'$unwind': '$command.indexes'},"
                     "{'$group': {'_id': '$command.indexes.name', 'active': {'$max': '$active'}, "
                     "'progress': {'$first': {'$cond': {'if': {'$and': [{'$eq': [{'$type': '$progress'}, 'object']},"
                     "{'$gt': ['$progress.total', 0]}]}, 'then': {'$divide': ['$progress.done', '$progress.total']},"
                     "'else': '$$REMOVE'}}}}}], 'cursor': {}}");
    assert_ok(&r);
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 0u);
    bson_doc_free(&r);
    fails("loja", "{'aggregate': 1, 'pipeline': [{'$currentOp': {}}], 'cursor': {}}", 73);
    fails("admin", "{'aggregate': 1, 'pipeline': [{'$currentOp': {}}, {'$lookup': {}}], 'cursor': {}}", 40324);

    /* the find Compass tries first, with a computed projection */
    r = run("loja", "{'find': 'c', 'filter': {'n': 3}, 'projection': {'_id': 0, '__doc': '$$ROOT', "
                    "'__size': {'$bsonSize': '$$ROOT'}}, 'skip': 0, 'limit': 25}");
    assert_ok(&r);
    cr_assert_eq(int_at(&r, "cursor.firstBatch.0.__doc.n"), 3);
    cr_assert_gt(int_at(&r, "cursor.firstBatch.0.__size"), 20);
    bson_doc_free(&r);
}

Test(server, data_survives_a_restart)
{
    insert_numbers("c", 0, 5);
    ok("loja", "{'createIndexes': 'c', 'indexes': [{'key': {'n': 1}, 'name': 'n_1'}]}");
    server_test_connection_free(conn);
    server_destroy(srv);
    ServerConfig cfg;
    server_config_defaults(&cfg);
    cfg.data_dir = DATA_DIR;
    cfg.no_listen = true;
    char err[256];
    cr_assert_eq(server_create(&cfg, &srv, err, sizeof(err)), NOSQLITE_OK, "%s", err);
    conn = server_test_connection(srv);
    BsonDoc r = run("loja", "{'count': 'c'}");
    cr_assert_eq(int_at(&r, "n"), 5);
    bson_doc_free(&r);
    r = run("loja", "{'listIndexes': 'c'}");
    cr_assert_eq(count_at(&r, "cursor.firstBatch"), 2u);
    bson_doc_free(&r);
}

Test(server, the_data_directory_is_locked)
{
    ServerConfig cfg;
    server_config_defaults(&cfg);
    cfg.data_dir = DATA_DIR;
    cfg.no_listen = true;
    Server *other = NULL;
    char err[256];
    cr_assert_neq(server_create(&cfg, &other, err, sizeof(err)), NOSQLITE_OK);
    cr_assert(strstr(err, "in use") != NULL, "%s", err);
}

Test(server, server_versions)
{
    cr_assert_eq(server_wire_version_for("4.4"), 9);
    cr_assert_eq(server_wire_version_for("5.0.3"), 13);
    cr_assert_eq(server_wire_version_for("6.0"), 17);
    cr_assert_eq(server_wire_version_for("7.0"), 21);
    cr_assert_eq(server_wire_version_for("8.0.1"), 25);
    cr_assert_eq(server_wire_version_for("3.6"), 0);
    cr_assert_eq(server_wire_version_for("6.01"), 0);
}
