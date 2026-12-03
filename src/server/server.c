#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../bson/json.h"
#include "../core/util/bytes.h"
#include "../errors/storage_error.h"
#include "server_internal.h"

#define ACCEPT_POLL_MS 500
#define REAP_INTERVAL_MS 10000
#define LOG_WIRE_MAX_BYTES (64u * 1024u)
#define LOG_COMMAND_MAX_CHARS 2000
#define SHUTDOWN_WAIT_MS 30000
#define MONGO_SHUTDOWN_IN_PROGRESS 91

static char *dup_str(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p != NULL) {
        memcpy(p, s, n);
    }
    return p;
}

/* ======================================================================== */
/* configuration                                                            */
/* ======================================================================== */

static const struct {
    const char *version;
    int wire;
} WIRE_VERSIONS[] = {{"4.4", 9}, {"5.0", 13}, {"6.0", 17}, {"7.0", 21}, {"8.0", 25}};

void server_config_defaults(ServerConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->bind = "127.0.0.1";
    cfg->port = 27017;
    cfg->data_dir = "./data";
    cfg->max_connections = 1000;
    cfg->idle_timeout_s = 0;
    cfg->message_timeout_s = 30;
    cfg->max_cursors = 10000;
    cfg->cursor_timeout_s = 600;
    cfg->version = "6.0.0";
    cfg->max_wire_version = 17;
}

int server_wire_version_for(const char *version) {
    if (version == NULL) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(WIRE_VERSIONS) / sizeof(WIRE_VERSIONS[0]); i++) {
        size_t n = strlen(WIRE_VERSIONS[i].version);
        if (strncmp(version, WIRE_VERSIONS[i].version, n) == 0 && (version[n] == '\0' || version[n] == '.')) {
            return WIRE_VERSIONS[i].wire;
        }
    }
    return 0;
}

int server_port(const Server *srv) {
    return srv->port;
}

/* ======================================================================== */
/* logging                                                                  */
/* ======================================================================== */

static void log_text(Server *srv, const char *text) {
    char ts[40];
    json_format_date(plat_time_now_ms(), ts);
    plat_mutex_lock(srv->mu);
    fprintf(stderr, "%s %s\n", ts, text);
    fflush(stderr);
    plat_mutex_unlock(srv->mu);
}

void server_log(Server *srv, const char *fmt, ...) {
    char stack[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(stack, sizeof(stack), fmt, ap);
    va_end(ap);
    char *text = stack;
    if (n >= (int)sizeof(stack)) {
        char *big = malloc((size_t)n + 1);
        if (big != NULL) {
            va_start(ap, fmt);
            vsnprintf(big, (size_t)n + 1, fmt, ap);
            va_end(ap);
            text = big;
        }
    }
    log_text(srv, text);
    if (text != stack) {
        free(text);
    }
}

static long long conn_id_of(const Connection *conn) {
    return conn != NULL ? (long long)conn->id : 0;
}

static void log_hex(Server *srv, const Connection *conn, const char *what, const uint8_t *p, size_t n) {
    Buf b;
    buf_init(&b);
    size_t shown = n < LOG_WIRE_MAX_BYTES ? n : LOG_WIRE_MAX_BYTES;
    buf_printf(&b, "[conn%lld] %s, %llu bytes:", conn_id_of(conn), what, (unsigned long long)n);
    for (size_t off = 0; off < shown; off += 16) {
        buf_printf(&b, "\n    %06llx ", (unsigned long long)off);
        for (size_t i = 0; i < 16; i++) {
            if (off + i < shown) {
                buf_printf(&b, " %02x", p[off + i]);
            } else {
                buf_puts(&b, "   ");
            }
        }
        buf_puts(&b, "  |");
        for (size_t i = 0; i < 16 && off + i < shown; i++) {
            uint8_t ch = p[off + i];
            buf_putc(&b, ch >= 32 && ch < 127 ? (char)ch : '.');
        }
        buf_putc(&b, '|');
    }
    if (shown < n) {
        buf_printf(&b, "\n    ... %llu more bytes", (unsigned long long)(n - shown));
    }
    const char *text = buf_cstr(&b);
    if (text != NULL) {
        log_text(srv, text);
    }
    buf_free(&b);
}

/* Relaxed JSON of a command, cut at `max` characters. Caller frees. */
static char *command_text(const uint8_t *cmd, size_t len, size_t max) {
    char *text = bson_to_json_string(cmd, len, JSON_RELAXED);
    if (text != NULL && strlen(text) > max) {
        memcpy(text + max - 3, "...", 4);
    }
    return text;
}

static void hex_line(Buf *b, char marker, const uint8_t *p, size_t n) {
    static const char digits[] = "0123456789abcdef";
    buf_putc(b, marker);
    buf_putc(b, ' ');
    for (size_t i = 0; i < n; i++) {
        buf_putc(b, digits[p[i] >> 4]);
        buf_putc(b, digits[p[i] & 15]);
    }
    buf_putc(b, '\n');
}

/* --capture: one text file per server run, nosqlited-<start time>.hex. Each
 * exchange is a '#' comment (connection, database, command as JSON), a '>'
 * line with the request and a '<' line with the reply (absent for
 * moreToCome), both in hex. Exchanges are appended whole, in the order
 * they finished, so replaying the file in order reproduces the session
 * (tests/fixtures/ and tests/server/fixtures_test.c). */
static void capture_exchange(Server *srv, const Connection *conn, const char *db, const char *text,
                             const uint8_t *req, size_t req_len, const uint8_t *rep, size_t rep_len) {
    char path[1024];
    snprintf(path, sizeof(path), "%s%cnosqlited-%lld.hex", srv->capture_dir, PLAT_PATH_SEP,
             (long long)srv->start_wall_ms);
    Buf b;
    buf_init(&b);
    buf_printf(&b, "# conn%lld %s: %s\n", conn_id_of(conn), db, text != NULL ? text : "?");
    hex_line(&b, '>', req, req_len);
    if (rep_len > 0) {
        hex_line(&b, '<', rep, rep_len);
    }
    if (!b.oom) {
        plat_mutex_lock(srv->mu);
        FILE *f = fopen(path, "ab");
        if (f != NULL) {
            fwrite(b.data, 1, b.len, f);
            fclose(f);
        }
        plat_mutex_unlock(srv->mu);
    }
    buf_free(&b);
}

/* ======================================================================== */
/* commands                                                                 */
/* ======================================================================== */

static void append_error(BsonBuilder *b, const NsError *err) {
    char buf[32];
    int code = err->code != 0 ? err->code : MONGO_INTERNAL_ERROR;
    bson_append_double(b, "ok", 0.0);
    bson_append_string(b, "errmsg", err->msg[0] != '\0' ? err->msg : "unknown error");
    bson_append_int32(b, "code", code);
    bson_append_string(b, "codeName", mongo_code_name(code, buf));
    if (err->details_len > 0) {
        BsonIter it;
        bson_iter_init(&it, err->details, err->details_len);
        while (bson_iter_next(&it)) {
            bson_append_iter(b, &it);
        }
    }
}

static void reap_cursors_if_due(Server *srv) {
    int64_t now = plat_monotonic_ms();
    if (now - srv->last_reap_ms >= REAP_INTERVAL_MS) {
        srv->last_reap_ms = now;
        cursors_reap(&srv->cursors, now);
    }
}

static bool is_write_statement_command(const char *name) {
    return strcmp(name, "insert") == 0 || strcmp(name, "update") == 0 || strcmp(name, "delete") == 0;
}

/* Runs the command of `req`, appending the reply fields to `b`. */
static int run_command(Server *srv, Connection *conn, const WireRequest *req, BsonBuilder *b, NsError *err) {
    const uint8_t *cmd = req->command.data;
    size_t len = req->command.len;
    BsonIter it;
    if (!bson_iter_init(&it, cmd, len) || !bson_iter_next(&it)) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_FAILED_TO_PARSE, "the command document is empty");
    }
    const char *name = it.key;
    BsonValue v;
    /* A standalone server has no transactions; mongod answers the same. */
    if ((bson_find(cmd, len, "startTransaction", &v) && bson_is_truthy(&v)) ||
        (bson_find(cmd, len, "autocommit", &v) && v.type == BSON_TYPE_BOOL && !v.v.boolean)) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_ILLEGAL_OPERATION,
                        "Transaction numbers are only allowed on a replica set member or mongos");
    }
    const CmdDef *def = commands_find(name);
    if (def == NULL) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_COMMAND_NOT_FOUND, "no such command: '%s'", name);
    }
    if ((def->flags & CMD_ADMIN_ONLY) && strcmp(req->db, "admin") != 0) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_UNAUTHORIZED,
                        "%s may only be run against the admin database.", name);
    }
    CmdCtx c = {.srv = srv,
                .conn = conn,
                .db = req->db,
                .cmd = cmd,
                .len = len,
                .name = name,
                .arg = it.value,
                .reply = b,
                .err = err,
                .legacy = req->header.opcode == WIRE_OP_QUERY};
    if (def->flags & CMD_NO_LOCK) {
        return def->fn(&c);
    }
    if (srv->env == NULL) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_SHUTDOWN_IN_PROGRESS, "The server is shutting down");
    }
    env_lock(srv->env);
    reap_cursors_if_due(srv);
    int rc = def->fn(&c);
    if (def->flags & CMD_WRITE) {
        /* Hand the dirty pages to the OS after every write command, so a
         * crash of this process loses nothing (fsync is left to the fsync
         * command and to shutdown). */
        int frc = env_flush(srv->env);
        if (frc != NOSQLITE_OK) {
            server_log(srv, "[conn%lld] writing pages failed: %s", conn_id_of(conn), nosqlite_strerror(frc));
            if (rc == NOSQLITE_OK) {
                bson_builder_reset(b);
                rc = ns_error(err, frc, MONGO_INTERNAL_ERROR, "writing to the database files failed: %s",
                              nosqlite_strerror(frc));
            }
        }
    }
    env_unlock(srv->env);
    return rc;
}

static int32_t next_request_id(Server *srv) {
    plat_mutex_lock(srv->mu);
    int32_t id = ++srv->next_request_id;
    plat_mutex_unlock(srv->mu);
    return id;
}

int server_handle_message(Server *srv, Connection *conn, const uint8_t *msg, size_t len, Buf *reply) {
    buf_clear(reply);
    if (srv->cfg.log_wire) {
        log_hex(srv, conn, "request", msg, len);
    }
    WireRequest req;
    NsError err;
    ns_error_clear(&err);
    int rc = wire_parse(msg, len, &req, &err);
    if (rc != NOSQLITE_OK) {
        server_log(srv, "[conn%lld] closing the connection: %s", conn_id_of(conn), err.msg);
        wire_request_free(&req);
        return rc;
    }
    const char *name = bson_first_key(req.command.data, req.command.len);
    if (name == NULL) {
        name = "";
    }
    char *text = NULL;
    if (srv->cfg.log_commands || srv->capture_dir != NULL) {
        text = command_text(req.command.data, req.command.len, LOG_COMMAND_MAX_CHARS);
    }

    int64_t started = plat_monotonic_ms();
    BsonBuilder b;
    bson_builder_init_max(&b, WIRE_MAX_MESSAGE - 1024);
    rc = run_command(srv, conn, &req, &b, &err);
    if (rc == NOSQLITE_OK && bson_builder_error(&b) != NOSQLITE_OK) {
        rc = ns_error(&err, bson_builder_error(&b), MONGO_BSON_OBJECT_TOO_LARGE,
                      "the reply would exceed the maximum message size");
    }
    if (rc != NOSQLITE_OK) {
        bson_builder_reset(&b);
        append_error(&b, &err);
    } else {
        bson_append_double(&b, "ok", 1.0);
    }
    BsonDoc doc = {0};
    if (bson_builder_finish(&b, &doc) != NOSQLITE_OK) {
        NsError oom;
        ns_error(&oom, NOSQLITE_ERR_OUT_OF_MEMORY, MONGO_INTERNAL_ERROR, "out of memory building the reply");
        bson_builder_reset(&b);
        append_error(&b, &oom);
        bson_builder_finish(&b, &doc);
    }
    bson_builder_free(&b);
    int64_t elapsed = plat_monotonic_ms() - started;

    if (srv->cfg.log_commands) {
        if (rc == NOSQLITE_OK) {
            server_log(srv, "[conn%lld] %s: %s -> ok (%lld ms)", conn_id_of(conn), req.db, text != NULL ? text : "?",
                       (long long)elapsed);
        } else {
            char buf[32];
            server_log(srv, "[conn%lld] %s: %s -> error %d %s: %s (%lld ms)", conn_id_of(conn), req.db,
                       text != NULL ? text : "?", err.code, mongo_code_name(err.code, buf), err.msg, (long long)elapsed);
        }
    }

    if (!req.more_to_come && doc.data != NULL) {
        wire_build_reply(&req, next_request_id(srv), doc.data, doc.len, reply);
    }
    plat_mutex_lock(srv->mu);
    Counters *k = &srv->counters;
    k->requests++;
    k->bytes_in += (int64_t)len;
    k->bytes_out += (int64_t)reply->len;
    if (strcmp(name, "find") == 0) {
        k->query++;
    } else if (strcmp(name, "getMore") == 0) {
        k->getmore++;
    } else if (!is_write_statement_command(name)) {
        k->command++;
    }
    plat_mutex_unlock(srv->mu);

    if (reply->len > 0 && srv->cfg.log_wire) {
        log_hex(srv, conn, "reply", reply->data, reply->len);
    }
    if (srv->capture_dir != NULL) {
        capture_exchange(srv, conn, req.db, text, msg, len, reply->data, reply->len);
    }
    free(text);
    bson_doc_free(&doc);
    wire_request_free(&req);
    return reply->oom ? NOSQLITE_ERR_OUT_OF_MEMORY : NOSQLITE_OK;
}

/* ======================================================================== */
/* connections                                                              */
/* ======================================================================== */

Connection *server_test_connection(Server *srv) {
    Connection *conn = calloc(1, sizeof(Connection));
    if (conn == NULL) {
        return NULL;
    }
    conn->srv = srv;
    conn->sock = PLAT_INVALID_SOCKET;
    conn->test = true;
    plat_mutex_lock(srv->mu);
    conn->id = ++srv->next_conn_id;
    plat_mutex_unlock(srv->mu);
    snprintf(conn->peer, sizeof(conn->peer), "127.0.0.1:%d", 40000 + (int)(conn->id % 20000));
    snprintf(conn->local, sizeof(conn->local), "127.0.0.1:%d", srv->port);
    return conn;
}

void server_test_connection_free(Connection *conn) {
    free(conn);
}

static void unlink_connection(Server *srv, Connection *conn) {
    plat_mutex_lock(srv->mu);
    for (Connection **p = &srv->conns; *p != NULL; p = &(*p)->next) {
        if (*p == conn) {
            *p = conn->next;
            srv->nconns--;
            break;
        }
    }
    plat_mutex_unlock(srv->mu);
}

typedef enum { WAIT_READY, WAIT_IDLE, WAIT_STOPPING, WAIT_ERROR } WaitResult;

/* Waits for the first byte of the next message, checking for shutdown. */
static WaitResult wait_for_message(Server *srv, Connection *conn) {
    int64_t start = plat_monotonic_ms();
    int64_t idle_ms = (int64_t)srv->cfg.idle_timeout_s * 1000;
    for (;;) {
        if (srv->stopping) {
            return WAIT_STOPPING;
        }
        int r = plat_wait_readable(conn->sock, ACCEPT_POLL_MS);
        if (r > 0) {
            return WAIT_READY;
        }
        if (r < 0) {
            return WAIT_ERROR;
        }
        if (idle_ms > 0 && plat_monotonic_ms() - start >= idle_ms) {
            return WAIT_IDLE;
        }
    }
}

static void connection_thread(void *arg) {
    Connection *conn = arg;
    Server *srv = conn->srv;
    int msg_ms = srv->cfg.message_timeout_s > 0 ? srv->cfg.message_timeout_s * 1000 : 30000;
    Buf msg, reply;
    buf_init(&msg);
    buf_init(&reply);
    const char *why = "end of stream";
    for (;;) {
        WaitResult w = wait_for_message(srv, conn);
        if (w != WAIT_READY) {
            why = w == WAIT_IDLE ? "idle timeout" : w == WAIT_STOPPING ? "server shutting down" : "socket error";
            break;
        }
        uint8_t header[WIRE_HEADER_SIZE];
        int r = plat_recv_all(conn->sock, header, sizeof(header), msg_ms);
        if (r == 0) {
            break; /* the client closed the connection */
        }
        if (r < 0) {
            why = "error or timeout reading a message header";
            break;
        }
        int32_t length = (int32_t)get_u32(header);
        if (length < WIRE_HEADER_SIZE || length > WIRE_MAX_MESSAGE) {
            why = "invalid message length";
            server_log(srv, "[conn%lld] message length %ld is outside [16, %d]", (long long)conn->id, (long)length,
                       WIRE_MAX_MESSAGE);
            break;
        }
        buf_clear(&msg);
        if (!buf_append(&msg, header, sizeof(header)) || !buf_reserve(&msg, (size_t)length - sizeof(header))) {
            why = "out of memory";
            break;
        }
        if (length > WIRE_HEADER_SIZE) {
            r = plat_recv_all(conn->sock, msg.data + sizeof(header), (size_t)length - sizeof(header), msg_ms);
            if (r <= 0) {
                why = r == 0 ? "end of stream in the middle of a message" : "error or timeout reading a message";
                break;
            }
        }
        msg.len = (size_t)length;
        if (server_handle_message(srv, conn, msg.data, msg.len, &reply) != NOSQLITE_OK) {
            why = "malformed message";
            break;
        }
        if (reply.len > 0 && plat_send_all(conn->sock, reply.data, reply.len) != NOSQLITE_OK) {
            why = "error sending a reply";
            break;
        }
        /* Do not keep megabytes around for an idle connection. */
        if (msg.cap > 1024 * 1024) {
            buf_free(&msg);
            buf_init(&msg);
        }
        if (reply.cap > 1024 * 1024) {
            buf_free(&reply);
            buf_init(&reply);
        }
    }
    buf_free(&msg);
    buf_free(&reply);
    server_log(srv, "[conn%lld] connection from %s closed (%s)", (long long)conn->id, conn->peer, why);
    /* Unlink before closing, so server_destroy never shuts down a closed
     * (and possibly reused) socket. server_destroy may free the server as
     * soon as the last connection is unlinked: do not touch srv after it. */
    unlink_connection(srv, conn);
    plat_socket_close(conn->sock);
    free(conn);
}

static void start_connection(Server *srv, PlatSocket sock, const char *peer) {
    Connection *conn = calloc(1, sizeof(Connection));
    if (conn == NULL) {
        plat_socket_close(sock);
        return;
    }
    conn->srv = srv;
    conn->sock = sock;
    snprintf(conn->peer, sizeof(conn->peer), "%s", peer);
    if (plat_socket_local_name(sock, conn->local, sizeof(conn->local)) != NOSQLITE_OK) {
        snprintf(conn->local, sizeof(conn->local), "?");
    }
    plat_mutex_lock(srv->mu);
    bool full = srv->nconns >= srv->cfg.max_connections;
    if (!full) {
        conn->id = ++srv->next_conn_id;
        conn->next = srv->conns;
        srv->conns = conn;
        srv->nconns++;
        srv->total_conns++;
    }
    int open = srv->nconns;
    plat_mutex_unlock(srv->mu);
    if (full) {
        server_log(srv, "connection from %s refused: %d connections are open (--max-connections)", peer, open);
        plat_socket_close(sock);
        free(conn);
        return;
    }
    server_log(srv, "[conn%lld] connection accepted from %s (%d open)", (long long)conn->id, peer, open);
    if (plat_thread_start(connection_thread, conn) != NOSQLITE_OK) {
        server_log(srv, "[conn%lld] cannot start a thread; closing", (long long)conn->id);
        unlink_connection(srv, conn);
        plat_socket_close(sock);
        free(conn);
    }
}

/* ======================================================================== */
/* life cycle                                                               */
/* ======================================================================== */

static int fail(Server *srv, int rc, char *errbuf, size_t errlen, const char *fmt, ...) NS_FORMAT_PRINTF(5, 6);

static int fail(Server *srv, int rc, char *errbuf, size_t errlen, const char *fmt, ...) {
    if (errbuf != NULL && errlen > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(errbuf, errlen, fmt, ap);
        va_end(ap);
    }
    server_destroy(srv);
    return rc;
}

static int open_listeners(Server *srv, char *errbuf, size_t errlen) {
    char *list = dup_str(srv->cfg.bind);
    if (list == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    int port = srv->cfg.port;
    int rc = NOSQLITE_OK;
    for (char *tok = list; tok != NULL && rc == NOSQLITE_OK;) {
        char *comma = strchr(tok, ',');
        if (comma != NULL) {
            *comma = '\0';
        }
        while (*tok == ' ') {
            tok++;
        }
        size_t n = strlen(tok);
        while (n > 0 && tok[n - 1] == ' ') {
            tok[--n] = '\0';
        }
        const char *ip = strcmp(tok, "localhost") == 0 ? "127.0.0.1" : tok;
        if (n == 0) {
            /* ignore empty items ("a,,b") */
        } else if (!plat_ip_is_valid(ip)) {
            snprintf(errbuf, errlen, "invalid bind address '%s' (use numeric IPv4/IPv6 addresses, e.g. 127.0.0.1)", tok);
            rc = NOSQLITE_ERR_INVALID_ARGUMENT;
        } else if (srv->nlisteners == MAX_LISTENERS) {
            snprintf(errbuf, errlen, "too many bind addresses (at most %d)", MAX_LISTENERS);
            rc = NOSQLITE_ERR_INVALID_ARGUMENT;
        } else {
            int bound = 0;
            rc = plat_listen(ip, port, &srv->listeners[srv->nlisteners], &bound);
            if (rc != NOSQLITE_OK) {
                snprintf(errbuf, errlen, "cannot listen on %s port %d: %s", ip, port, nosqlite_strerror(rc));
            } else {
                srv->nlisteners++;
                port = bound; /* port 0: every address shares the port picked first */
                if (!plat_ip_is_loopback(ip)) {
                    server_log(srv,
                               "WARNING: listening on %s, which is not a loopback address. noSqlite has no "
                               "authentication: anyone who can reach port %d can read and change every database.",
                               ip, bound);
                }
            }
        }
        tok = comma != NULL ? comma + 1 : NULL;
    }
    free(list);
    if (rc == NOSQLITE_OK && srv->nlisteners == 0) {
        snprintf(errbuf, errlen, "no bind address given");
        rc = NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    srv->port = port;
    return rc;
}

int server_create(const ServerConfig *cfg, Server **out, char *errbuf, size_t errlen) {
    *out = NULL;
    if (errbuf != NULL && errlen > 0) {
        errbuf[0] = '\0';
    }
    Server *srv = calloc(1, sizeof(Server));
    if (srv == NULL) {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "out of memory");
        }
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    for (int i = 0; i < MAX_LISTENERS; i++) {
        srv->listeners[i] = PLAT_INVALID_SOCKET;
    }
    srv->cfg = *cfg;
    srv->mu = plat_mutex_create();
    srv->bind_copy = dup_str(cfg->bind != NULL && cfg->bind[0] != '\0' ? cfg->bind : "127.0.0.1");
    srv->data_dir = dup_str(cfg->data_dir != NULL && cfg->data_dir[0] != '\0' ? cfg->data_dir : "./data");
    if (cfg->capture_dir != NULL && cfg->capture_dir[0] != '\0') {
        srv->capture_dir = dup_str(cfg->capture_dir);
        if (srv->capture_dir == NULL) {
            return fail(srv, NOSQLITE_ERR_OUT_OF_MEMORY, errbuf, errlen, "out of memory");
        }
    }
    if (srv->mu == NULL || srv->bind_copy == NULL || srv->data_dir == NULL) {
        return fail(srv, NOSQLITE_ERR_OUT_OF_MEMORY, errbuf, errlen, "out of memory");
    }
    srv->cfg.bind = srv->bind_copy;
    srv->cfg.data_dir = srv->data_dir;
    srv->cfg.capture_dir = srv->capture_dir;
    snprintf(srv->version, sizeof(srv->version), "%s", cfg->version != NULL ? cfg->version : "6.0.0");
    srv->cfg.version = srv->version;
    if (srv->cfg.max_wire_version <= 0) {
        srv->cfg.max_wire_version = server_wire_version_for(srv->version);
    }
    if (srv->cfg.max_wire_version <= 0) {
        return fail(srv, NOSQLITE_ERR_INVALID_ARGUMENT, errbuf, errlen,
                    "unsupported server version '%s' (choose 4.4, 5.0, 6.0, 7.0 or 8.0)", srv->version);
    }
    if (cfg->port < 0 || cfg->port > 65535) {
        return fail(srv, NOSQLITE_ERR_INVALID_ARGUMENT, errbuf, errlen, "invalid port %d", cfg->port);
    }
    if (srv->cfg.max_connections <= 0) {
        srv->cfg.max_connections = 1000;
    }
    srv->port = cfg->port;
    srv->start_ms = plat_monotonic_ms();
    srv->last_reap_ms = srv->start_ms;
    srv->start_wall_ms = plat_time_now_ms();
    cursors_init(&srv->cursors, cfg->max_cursors > 0 ? (size_t)cfg->max_cursors : 0,
                 cfg->cursor_timeout_s > 0 ? (int64_t)cfg->cursor_timeout_s * 1000 : 0);
    if (srv->capture_dir != NULL) {
        /* Captures become fixtures in the repository: keep the machine name out. */
        snprintf(srv->hostname, sizeof(srv->hostname), "localhost");
    } else {
        plat_hostname(srv->hostname, sizeof(srv->hostname));
    }

    int rc = env_open(srv->data_dir, &srv->env);
    if (rc == NOSQLITE_ERR_LOCKED) {
        return fail(srv, rc, errbuf, errlen, "data directory '%s' is in use by another process (nosqlited or nosqlite)",
                    srv->data_dir);
    }
    if (rc != NOSQLITE_OK) {
        return fail(srv, rc, errbuf, errlen, "cannot open data directory '%s': %s", srv->data_dir,
                    nosqlite_strerror(rc));
    }
    if (srv->capture_dir != NULL && plat_mkdir(srv->capture_dir) != NOSQLITE_OK) {
        return fail(srv, NOSQLITE_ERR_IO, errbuf, errlen, "cannot create the capture directory '%s'", srv->capture_dir);
    }
    if (!cfg->no_listen) {
        rc = plat_net_init();
        if (rc != NOSQLITE_OK) {
            return fail(srv, rc, errbuf, errlen, "cannot initialize networking: %s", nosqlite_strerror(rc));
        }
        char why[300] = "";
        rc = open_listeners(srv, why, sizeof(why));
        if (rc != NOSQLITE_OK) {
            return fail(srv, rc, errbuf, errlen, "%s", why);
        }
    }
    snprintf(srv->host_port, sizeof(srv->host_port), "%s:%d", srv->hostname, srv->port);
    *out = srv;
    return NOSQLITE_OK;
}

int server_run(Server *srv) {
    if (srv->cfg.no_listen || srv->nlisteners == 0) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    server_log(srv, "nosqlited listening on %s port %d (MongoDB %s, wire version %d); data directory %s",
               srv->cfg.bind, srv->port, srv->version, srv->cfg.max_wire_version, srv->data_dir);
    while (!srv->stopping) {
        PlatSocket client = PLAT_INVALID_SOCKET;
        char peer[80] = "?";
        int r = plat_accept_any(srv->listeners, srv->nlisteners, ACCEPT_POLL_MS, &client, peer, sizeof(peer));
        if (srv->stopping) {
            if (r > 0) {
                plat_socket_close(client);
            }
            break;
        }
        if (r > 0) {
            start_connection(srv, client, peer);
        } else if (r < 0) {
            plat_sleep_ms(50); /* e.g. out of file descriptors: do not spin */
        } else if (srv->env != NULL && plat_monotonic_ms() - srv->last_reap_ms >= REAP_INTERVAL_MS) {
            env_lock(srv->env);
            reap_cursors_if_due(srv);
            env_unlock(srv->env);
        }
    }
    server_log(srv, "shutting down");
    return NOSQLITE_OK;
}

void server_stop(Server *srv) {
    if (srv != NULL) {
        srv->stopping = 1;
    }
}

void server_destroy(Server *srv) {
    if (srv == NULL) {
        return;
    }
    srv->stopping = 1;
    for (int i = 0; i < srv->nlisteners; i++) {
        plat_socket_close(srv->listeners[i]);
        srv->listeners[i] = PLAT_INVALID_SOCKET;
    }
    srv->nlisteners = 0;
    int remaining = 0;
    if (srv->mu != NULL) {
        plat_mutex_lock(srv->mu);
        for (Connection *c = srv->conns; c != NULL; c = c->next) {
            plat_socket_shutdown(c->sock);
        }
        plat_mutex_unlock(srv->mu);
        for (int waited = 0;; waited += 20) {
            plat_mutex_lock(srv->mu);
            remaining = srv->nconns;
            plat_mutex_unlock(srv->mu);
            if (remaining == 0 || waited >= SHUTDOWN_WAIT_MS) {
                break;
            }
            plat_sleep_ms(20);
        }
    }
    if (remaining > 0) {
        /* A thread is stuck in a command: keep everything it may touch
         * alive, but make sure the data reaches the disk. */
        server_log(srv, "%d connection(s) did not finish; syncing the data and leaving them", remaining);
        env_lock(srv->env);
        env_sync(srv->env);
        env_unlock(srv->env);
        return;
    }
    if (srv->env != NULL) {
        env_lock(srv->env);
        cursors_free(&srv->cursors);
        int rc = env_sync(srv->env);
        env_unlock(srv->env);
        if (rc != NOSQLITE_OK && srv->mu != NULL) {
            server_log(srv, "syncing the databases failed: %s", nosqlite_strerror(rc));
        }
        env_close(srv->env);
        srv->env = NULL;
    } else {
        cursors_free(&srv->cursors);
    }
    plat_mutex_destroy(srv->mu);
    free(srv->bind_copy);
    free(srv->data_dir);
    free(srv->capture_dir);
    free(srv);
}
