#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bson/json.h"
#include "core/util/bytes.h"
#include "platform/net.h"
#include "platform/platform.h"
#include "server/server.h"
#include "server/wire.h"

/*
 * The server over real sockets on 127.0.0.1 (port picked by the OS).
 */

#define DATA_DIR "test_tcp_data"

static Server *srv;
static volatile int running;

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

static void run_thread(void *arg)
{
    server_run(arg);
    running = 0;
}

static void setup(void)
{
    clean_dir();
    ServerConfig cfg;
    server_config_defaults(&cfg);
    cfg.data_dir = DATA_DIR;
    cfg.port = 0;
    cfg.message_timeout_s = 1;
    char err[256];
    cr_assert_eq(server_create(&cfg, &srv, err, sizeof(err)), NOSQLITE_OK, "%s", err);
    cr_assert_gt(server_port(srv), 0);
    running = 1;
    cr_assert_eq(plat_thread_start(run_thread, srv), NOSQLITE_OK);
}

static void teardown(void)
{
    server_stop(srv);
    for (int i = 0; running && i < 500; i++) {
        plat_sleep_ms(10);
    }
    server_destroy(srv);
    clean_dir();
}

TestSuite(tcp, .init = setup, .fini = teardown);

static PlatSocket connect_client(void)
{
    PlatSocket s = PLAT_INVALID_SOCKET;
    cr_assert_eq(plat_connect("127.0.0.1", server_port(srv), &s), NOSQLITE_OK);
    return s;
}

static BsonDoc parse(const char *json)
{
    size_t n = strlen(json);
    char *text = malloc(n + 1);
    for (size_t i = 0; i <= n; i++) {
        text[i] = json[i] == '\'' ? '"' : json[i];
    }
    BsonDoc d = {0};
    JsonError err;
    int rc = json_to_bson(text, n, &d, &err);
    free(text);
    cr_assert_eq(rc, NOSQLITE_OK, "%s: %s", json, err.message);
    return d;
}

/* Sends a command (with $db inside the JSON) and reads the reply body.
 * Returns false instead of asserting so worker threads can use it. */
static bool roundtrip(PlatSocket s, const char *json, int32_t id, BsonDoc *out)
{
    BsonDoc cmd = parse(json);
    Buf msg;
    buf_init(&msg);
    bool ok = wire_build_msg(id, 0, cmd.data, cmd.len, NULL, NULL, 0, &msg) == NOSQLITE_OK &&
              plat_send_all(s, msg.data, msg.len) == NOSQLITE_OK;
    buf_free(&msg);
    bson_doc_free(&cmd);
    uint8_t header[16];
    if (!ok || plat_recv_all(s, header, sizeof(header), 5000) != 1) {
        return false;
    }
    WireHeader h;
    wire_read_header(header, &h);
    if (h.response_to != id || h.opcode != WIRE_OP_MSG || h.length < 21 + 5) {
        return false;
    }
    uint8_t *rest = malloc((size_t)h.length - 16);
    if (rest == NULL || plat_recv_all(s, rest, (size_t)h.length - 16, 5000) != 1) {
        free(rest);
        return false;
    }
    int rc = bson_doc_copy(out, rest + 5, (size_t)h.length - 21);
    free(rest);
    return rc == NOSQLITE_OK;
}

static double ok_of(const BsonDoc *d)
{
    BsonValue v;
    return bson_find(d->data, d->len, "ok", &v) ? bson_as_double(&v) : -1.0;
}

/* True when the server closed the connection within the timeout. */
static bool closed_by_server(PlatSocket s, int timeout_ms)
{
    uint8_t b;
    return plat_recv_all(s, &b, 1, timeout_ms) <= 0;
}

static void send_header(PlatSocket s, int32_t length)
{
    uint8_t h[16] = {0};
    put_u32(h, (uint32_t)length);
    put_u32(h + 4, 1);
    put_u32(h + 12, WIRE_OP_MSG);
    cr_assert_eq(plat_send_all(s, h, sizeof(h)), NOSQLITE_OK);
}

Test(tcp, hello_over_a_socket)
{
    PlatSocket s = connect_client();
    BsonDoc r = {0};
    cr_assert(roundtrip(s, "{'hello': 1, '$db': 'admin'}", 1, &r));
    cr_assert_eq(ok_of(&r), 1.0);
    bson_doc_free(&r);
    cr_assert(roundtrip(s, "{'insert': 'c', 'documents': [{'_id': 1}], '$db': 'loja'}", 2, &r));
    cr_assert_eq(ok_of(&r), 1.0);
    bson_doc_free(&r);
    cr_assert(roundtrip(s, "{'nope': 1, '$db': 'loja'}", 3, &r));
    cr_assert_eq(ok_of(&r), 0.0); /* an error reply keeps the connection open */
    bson_doc_free(&r);
    cr_assert(roundtrip(s, "{'ping': 1, '$db': 'admin'}", 4, &r));
    bson_doc_free(&r);
    plat_socket_close(s);
}

Test(tcp, invalid_lengths_close_the_connection)
{
    int32_t lengths[] = {8, 0, -5, WIRE_MAX_MESSAGE + 1};
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        PlatSocket s = connect_client();
        send_header(s, lengths[i]);
        cr_assert(closed_by_server(s, 3000), "length %d", (int)lengths[i]);
        plat_socket_close(s);
    }
    /* a well-formed header with a garbage body */
    PlatSocket s = connect_client();
    send_header(s, 40);
    uint8_t junk[24];
    memset(junk, 0xAB, sizeof(junk));
    cr_assert_eq(plat_send_all(s, junk, sizeof(junk)), NOSQLITE_OK);
    cr_assert(closed_by_server(s, 3000));
    plat_socket_close(s);
}

Test(tcp, a_partial_message_times_out)
{
    PlatSocket s = connect_client();
    send_header(s, 100);
    uint8_t part[10] = {0};
    cr_assert_eq(plat_send_all(s, part, sizeof(part)), NOSQLITE_OK);
    int64_t t0 = plat_monotonic_ms();
    cr_assert(closed_by_server(s, 5000));
    cr_assert_lt(plat_monotonic_ms() - t0, 4000);
    plat_socket_close(s);
}

Test(tcp, dropped_connections_do_not_affect_others)
{
    for (int i = 0; i < 10; i++) {
        PlatSocket s = connect_client();
        if (i % 2 == 0) {
            send_header(s, 200); /* half a message, then gone */
        }
        plat_socket_close(s);
    }
    PlatSocket s = connect_client();
    BsonDoc r = {0};
    cr_assert(roundtrip(s, "{'ping': 1, '$db': 'admin'}", 1, &r));
    cr_assert_eq(ok_of(&r), 1.0);
    bson_doc_free(&r);
    plat_socket_close(s);
}

typedef struct Worker {
    int index;
    volatile int done;
    int failures;
} Worker;

static void worker_thread(void *arg)
{
    Worker *w = arg;
    PlatSocket s = PLAT_INVALID_SOCKET;
    if (plat_connect("127.0.0.1", server_port(srv), &s) != NOSQLITE_OK) {
        w->failures = 1000;
        w->done = 1;
        return;
    }
    for (int i = 0; i < 50; i++) {
        char json[160];
        snprintf(json, sizeof(json), "{'insert': 'par', 'documents': [{'w': %d, 'i': %d}], '$db': 'loja'}", w->index, i);
        BsonDoc r = {0};
        if (!roundtrip(s, json, i + 1, &r) || ok_of(&r) != 1.0) {
            w->failures++;
        }
        bson_doc_free(&r);
    }
    plat_socket_close(s);
    w->done = 1;
}

Test(tcp, parallel_clients)
{
    Worker workers[4];
    for (int i = 0; i < 4; i++) {
        workers[i].index = i;
        workers[i].done = 0;
        workers[i].failures = 0;
        cr_assert_eq(plat_thread_start(worker_thread, &workers[i]), NOSQLITE_OK);
    }
    for (int i = 0; i < 4; i++) {
        for (int t = 0; !workers[i].done && t < 2000; t++) {
            plat_sleep_ms(10);
        }
        cr_assert(workers[i].done);
        cr_assert_eq(workers[i].failures, 0);
    }
    PlatSocket s = connect_client();
    BsonDoc r = {0};
    cr_assert(roundtrip(s, "{'count': 'par', '$db': 'loja'}", 1, &r));
    BsonValue n;
    cr_assert(bson_find(r.data, r.len, "n", &n));
    cr_assert_eq(bson_as_double(&n), 200.0);
    bson_doc_free(&r);
    plat_socket_close(s);
}
