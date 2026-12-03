#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../bson/json.h"
#include "../bson/uuid.h"
#include "../errors/storage_error.h"
#include "../query/matcher.h"
#include "server_internal.h"

/* ======================================================================== */
/* helpers                                                                  */
/* ======================================================================== */

int cmd_error(CmdCtx *c, int code, const char *fmt, ...) {
    c->err->code = code;
    c->err->details_len = 0;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->err->msg, sizeof(c->err->msg), fmt, ap);
    va_end(ap);
    return NOSQLITE_ERR_BAD_QUERY;
}

bool cmd_get(const CmdCtx *c, const char *field, BsonValue *out) {
    return bson_find(c->cmd, c->len, field, out);
}

bool cmd_get_bool(const CmdCtx *c, const char *field, bool def) {
    BsonValue v;
    return cmd_get(c, field, &v) ? bson_is_truthy(&v) : def;
}

int cmd_collection_name(CmdCtx *c, const char **out) {
    if (c->arg.type != BSON_TYPE_STRING || c->arg.v.str.len == 0) {
        return cmd_error(c, MONGO_INVALID_NAMESPACE, "collection name has invalid type %s",
                         c->arg.type == BSON_TYPE_STRING ? "empty string" : bson_type_name(c->arg.type));
    }
    if (memchr(c->arg.v.str.data, 0, c->arg.v.str.len) != NULL || !db_valid_collection_name(c->arg.v.str.data)) {
        return cmd_error(c, MONGO_INVALID_NAMESPACE, "Invalid namespace specified '%s.%s'", c->db, c->arg.v.str.data);
    }
    *out = c->arg.v.str.data;
    return NOSQLITE_OK;
}

int cmd_database(CmdCtx *c, bool create, Database **out) {
    *out = NULL;
    int rc = env_get_db(c->srv->env, c->db, create, out, c->err);
    if (rc == NOSQLITE_ERR_NOT_FOUND && !create) {
        ns_error_clear(c->err);
        return NOSQLITE_OK;
    }
    return rc;
}

int cmd_cursor_reply(CmdCtx *c, ServerCursor *cur, Collection *coll, int64_t batch_size, bool first_batch,
                     bool single_batch) {
    BsonBuilder *r = c->reply;
    bson_begin_document(r, "cursor");
    bson_begin_array(r, first_batch ? "firstBatch" : "nextBatch");
    int64_t count = 0;
    size_t bytes = 0;
    bool exhausted = false;
    int rc = NOSQLITE_OK;
    while (batch_size < 0 || count < batch_size) {
        if (cur->kind == CURSOR_DOCS) {
            if (cur->pos >= cur->docs.n) {
                exhausted = true;
                break;
            }
            BsonDoc *d = &cur->docs.docs[cur->pos];
            if (count > 0 && bytes + d->len > REPLY_BATCH_BYTES) {
                break;
            }
            bson_append_document(r, NULL, d->data, d->len);
            bytes += d->len;
            bson_doc_free(d);
            cur->pos++;
        } else {
            BsonDoc d = cur->pending;
            cur->pending.data = NULL;
            cur->pending.len = 0;
            if (d.data == NULL) {
                int got = coll != NULL ? find_cursor_next(cur->find, coll, &d, c->err) : 0;
                if (got < 0) {
                    rc = -got;
                    break;
                }
                if (got == 0) {
                    exhausted = true;
                    break;
                }
            }
            if (count > 0 && bytes + d.len > REPLY_BATCH_BYTES) {
                cur->pending = d;
                break;
            }
            bson_append_document(r, NULL, d.data, d.len);
            bytes += d.len;
            bson_doc_free(&d);
        }
        count++;
    }
    if (rc != NOSQLITE_OK) {
        if (cur->id == 0) {
            cursor_free(cur);
        }
        return rc;
    }
    if (!exhausted) {
        exhausted = cur->kind == CURSOR_DOCS ? cur->pos >= cur->docs.n
                                             : cur->pending.data == NULL && find_cursor_remaining(cur->find) == 0;
    }
    bson_end(r);
    int64_t id = 0;
    if (exhausted || single_batch) {
        if (cur->id != 0) {
            cursors_remove(&c->srv->cursors, cur->id);
        } else {
            cursor_free(cur);
        }
    } else if (cur->id == 0) {
        rc = cursors_add(&c->srv->cursors, cur, c->err);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
        id = cur->id;
    } else {
        cur->last_used_ms = plat_monotonic_ms();
        id = cur->id;
    }
    bson_append_int64(r, "id", id);
    /* ns comes from the cursor, which may have been freed: rebuild it. */
    return NOSQLITE_OK;
}

/* ======================================================================== */
/* handshake, sessions, diagnostics                                         */
/* ======================================================================== */

static int64_t conn_id(const CmdCtx *c) {
    return c->conn != NULL ? c->conn->id : 0;
}

static int cmd_hello(CmdCtx *c) {
    BsonBuilder *r = c->reply;
    bool legacy = strcmp(c->name, "hello") != 0;
    if (cmd_get_bool(c, "helloOk", false)) {
        bson_append_bool(r, "helloOk", true);
    }
    bson_append_bool(r, legacy ? "ismaster" : "isWritablePrimary", true);
    bson_append_int32(r, "maxBsonObjectSize", BSON_MAX_DOC_SIZE);
    bson_append_int32(r, "maxMessageSizeBytes", WIRE_MAX_MESSAGE);
    bson_append_int32(r, "maxWriteBatchSize", 100000);
    bson_append_datetime(r, "localTime", plat_time_now_ms());
    bson_append_int32(r, "logicalSessionTimeoutMinutes", 30);
    bson_append_int64(r, "connectionId", conn_id(c));
    bson_append_int32(r, "minWireVersion", 0);
    bson_append_int32(r, "maxWireVersion", c->srv->cfg.max_wire_version);
    bson_append_bool(r, "readOnly", false);
    BsonValue client;
    if (c->srv->cfg.log_commands && cmd_get(c, "client", &client) && client.type == BSON_TYPE_DOCUMENT) {
        char *text = bson_to_json_string(client.v.doc.data, client.v.doc.len, JSON_RELAXED);
        server_log(c->srv, "[conn%lld] client metadata: %s", (long long)conn_id(c), text != NULL ? text : "?");
        free(text);
    }
    return NOSQLITE_OK;
}

static int cmd_ping(CmdCtx *c) {
    (void)c;
    return NOSQLITE_OK;
}

static int cmd_build_info(CmdCtx *c) {
    BsonBuilder *r = c->reply;
    const char *v = c->srv->cfg.version;
    bson_append_string(r, "version", v);
    bson_append_string(r, "gitVersion", "nosqlite");
    bson_begin_array(r, "versionArray");
    int parts[4] = {0, 0, 0, 0};
    sscanf(v, "%d.%d.%d", &parts[0], &parts[1], &parts[2]);
    for (int i = 0; i < 4; i++) {
        bson_append_int32(r, NULL, parts[i]);
    }
    bson_end(r);
    bson_begin_array(r, "modules");
    bson_end(r);
    bson_append_string(r, "allocator", "system");
    bson_append_string(r, "javascriptEngine", "none");
    bson_append_string(r, "sysInfo", "deprecated");
    bson_begin_document(r, "openssl");
    bson_append_string(r, "running", "disabled");
    bson_append_string(r, "compiled", "disabled");
    bson_end(r);
    bson_begin_document(r, "buildEnvironment");
    bson_append_string(r, "distarch", "x86_64");
    bson_append_string(r, "target_arch", "x86_64");
    bson_append_string(r, "target_os", plat_os_type());
    bson_end(r);
    bson_append_int32(r, "bits", (int32_t)(sizeof(void *) * 8));
    bson_append_bool(r, "debug", false);
    bson_append_int32(r, "maxBsonObjectSize", BSON_MAX_DOC_SIZE);
    bson_begin_array(r, "storageEngines");
    bson_append_string(r, NULL, "nosqlite");
    bson_end(r);
    return NOSQLITE_OK;
}

static int cmd_whats_my_uri(CmdCtx *c) {
    bson_append_string(c->reply, "you", c->conn != NULL ? c->conn->peer : "127.0.0.1:0");
    return NOSQLITE_OK;
}

static int cmd_sessions(CmdCtx *c) {
    (void)c; /* sessions are accepted and ignored */
    return NOSQLITE_OK;
}

static int cmd_start_session(CmdCtx *c) {
    Uuid u;
    uuid_generate(&u);
    bson_begin_document(c->reply, "id");
    bson_append_binary(c->reply, "id", BSON_SUBTYPE_UUID, u.bytes, 16);
    bson_end(c->reply);
    bson_append_int32(c->reply, "timeoutMinutes", 30);
    return NOSQLITE_OK;
}

static int cmd_auth(CmdCtx *c) {
    return cmd_error(c, MONGO_AUTHENTICATION_FAILED, "Authentication failed. (noSqlite does not support authentication)");
}

static int cmd_logout(CmdCtx *c) {
    (void)c;
    return NOSQLITE_OK;
}

static int cmd_transaction(CmdCtx *c) {
    return cmd_error(c, MONGO_ILLEGAL_OPERATION, "Transaction numbers are only allowed on a replica set member or mongos");
}

static int cmd_get_log(CmdCtx *c) {
    BsonBuilder *r = c->reply;
    if (c->arg.type == BSON_TYPE_STRING && strcmp(c->arg.v.str.data, "*") == 0) {
        bson_begin_array(r, "names");
        bson_append_string(r, NULL, "global");
        bson_append_string(r, NULL, "startupWarnings");
        bson_end(r);
        return NOSQLITE_OK;
    }
    bson_append_int32(r, "totalLinesWritten", 0);
    bson_begin_array(r, "log");
    bson_end(r);
    return NOSQLITE_OK;
}

static int cmd_host_info(CmdCtx *c) {
    BsonBuilder *r = c->reply;
    bson_begin_document(r, "system");
    bson_append_datetime(r, "currentTime", plat_time_now_ms());
    bson_append_string(r, "hostname", c->srv->hostname);
    bson_append_int32(r, "cpuAddrSize", (int32_t)(sizeof(void *) * 8));
    bson_append_int64(r, "memSizeMB", (int64_t)plat_memory_mb());
    bson_append_int64(r, "memLimitMB", (int64_t)plat_memory_mb());
    bson_append_int32(r, "numCores", plat_cpu_count());
    bson_append_string(r, "cpuArch", "x86_64");
    bson_append_bool(r, "numaEnabled", false);
    bson_end(r);
    bson_begin_document(r, "os");
    bson_append_string(r, "type", plat_os_type());
    bson_append_string(r, "name", plat_os_type());
    bson_append_string(r, "version", "");
    bson_end(r);
    bson_begin_document(r, "extra");
    bson_end(r);
    return NOSQLITE_OK;
}

static int cmd_get_cmd_line_opts(CmdCtx *c) {
    BsonBuilder *r = c->reply;
    bson_begin_array(r, "argv");
    for (int i = 0; i < c->srv->cfg.argc; i++) {
        bson_append_string(r, NULL, c->srv->cfg.argv[i]);
    }
    bson_end(r);
    bson_begin_document(r, "parsed");
    bson_begin_document(r, "net");
    bson_append_string(r, "bindIp", c->srv->cfg.bind);
    bson_append_int32(r, "port", c->srv->port);
    bson_end(r);
    bson_begin_document(r, "storage");
    bson_append_string(r, "dbPath", c->srv->data_dir);
    bson_end(r);
    bson_end(r);
    return NOSQLITE_OK;
}

static int cmd_connection_status(CmdCtx *c) {
    BsonBuilder *r = c->reply;
    bson_begin_document(r, "authInfo");
    bson_begin_array(r, "authenticatedUsers");
    bson_end(r);
    bson_begin_array(r, "authenticatedUserRoles");
    bson_end(r);
    if (cmd_get_bool(c, "showPrivileges", false)) {
        bson_begin_array(r, "authenticatedUserPrivileges");
        bson_end(r);
    }
    bson_end(r);
    return NOSQLITE_OK;
}

static int cmd_get_parameter(CmdCtx *c) {
    bool all = c->arg.type == BSON_TYPE_STRING && strcmp(c->arg.v.str.data, "*") == 0;
    BsonValue v;
    bool any = false;
    char fcv[16];
    int major = 6, minor = 0;
    sscanf(c->srv->cfg.version, "%d.%d", &major, &minor);
    snprintf(fcv, sizeof(fcv), "%d.%d", major, minor);
    if (all || cmd_get(c, "featureCompatibilityVersion", &v)) {
        bson_begin_document(c->reply, "featureCompatibilityVersion");
        bson_append_string(c->reply, "version", fcv);
        bson_end(c->reply);
        any = true;
    }
    if (all || cmd_get(c, "authenticationMechanisms", &v)) {
        bson_begin_array(c->reply, "authenticationMechanisms");
        bson_end(c->reply);
        any = true;
    }
    if (!any) {
        return cmd_error(c, MONGO_INVALID_OPTIONS, "no option found to get");
    }
    return NOSQLITE_OK;
}

static int cmd_server_status(CmdCtx *c) {
    Server *s = c->srv;
    BsonBuilder *r = c->reply;
    int64_t now = plat_time_now_ms(), up = plat_monotonic_ms() - s->start_ms;
    plat_mutex_lock(s->mu);
    Counters k = s->counters;
    int current = s->nconns;
    int64_t total = s->total_conns;
    plat_mutex_unlock(s->mu);
    bson_append_string(r, "host", s->host_port);
    bson_append_string(r, "version", s->cfg.version);
    bson_append_string(r, "process", "nosqlited");
    bson_append_int64(r, "pid", plat_getpid());
    bson_append_double(r, "uptime", (double)up / 1000.0);
    bson_append_int64(r, "uptimeMillis", up);
    bson_append_int64(r, "uptimeEstimate", up / 1000);
    bson_append_datetime(r, "localTime", now);
    bson_begin_document(r, "connections");
    bson_append_int32(r, "current", current);
    bson_append_int32(r, "available", s->cfg.max_connections - current);
    bson_append_int64(r, "totalCreated", total);
    bson_append_int32(r, "active", current);
    bson_end(r);
    bson_begin_document(r, "opcounters");
    bson_append_int64(r, "insert", k.insert);
    bson_append_int64(r, "query", k.query);
    bson_append_int64(r, "update", k.update);
    bson_append_int64(r, "delete", k.del);
    bson_append_int64(r, "getmore", k.getmore);
    bson_append_int64(r, "command", k.command);
    bson_end(r);
    bson_begin_document(r, "network");
    bson_append_int64(r, "bytesIn", k.bytes_in);
    bson_append_int64(r, "bytesOut", k.bytes_out);
    bson_append_int64(r, "numRequests", k.requests);
    bson_end(r);
    bson_begin_document(r, "mem");
    bson_append_int32(r, "bits", (int32_t)(sizeof(void *) * 8));
    bson_append_int32(r, "resident", 0);
    bson_append_int32(r, "virtual", 0);
    bson_append_int32(r, "mapped", 0);
    bson_append_bool(r, "supported", false);
    bson_end(r);
    /* One command runs at a time (the global lock), so nothing ever queues
     * in the engine itself. */
    bson_begin_document(r, "globalLock");
    bson_append_int64(r, "totalTime", up * 1000);
    bson_begin_document(r, "currentQueue");
    bson_append_int32(r, "total", 0);
    bson_append_int32(r, "readers", 0);
    bson_append_int32(r, "writers", 0);
    bson_end(r);
    bson_begin_document(r, "activeClients");
    bson_append_int32(r, "total", 1);
    bson_append_int32(r, "readers", 0);
    bson_append_int32(r, "writers", 0);
    bson_end(r);
    bson_end(r);
    bson_begin_document(r, "metrics");
    bson_begin_document(r, "cursor");
    bson_append_int64(r, "timedOut", (int64_t)s->cursors.timed_out);
    bson_begin_document(r, "open");
    bson_append_int64(r, "total", (int64_t)s->cursors.n);
    bson_end(r);
    bson_end(r);
    bson_end(r);
    bson_begin_document(r, "storageEngine");
    bson_append_string(r, "name", "nosqlite");
    bson_append_bool(r, "supportsCommittedReads", false);
    bson_append_bool(r, "persistent", true);
    bson_end(r);
    return NOSQLITE_OK;
}

/* ======================================================================== */
/* databases and collections                                                */
/* ======================================================================== */

static int cmd_list_databases(CmdCtx *c) {
    BsonValue filter;
    Matcher *m = NULL;
    if (cmd_get(c, "filter", &filter) && filter.type == BSON_TYPE_DOCUMENT) {
        int rc = matcher_compile(filter.v.doc.data, filter.v.doc.len, &m, c->err);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    bool name_only = cmd_get_bool(c, "nameOnly", false);
    char **names = NULL;
    size_t count = 0;
    int rc = env_list_dbs(c->srv->env, &names, &count);
    if (rc != NOSQLITE_OK) {
        matcher_free(m);
        return ns_error_from_rc(c->err, rc);
    }
    BsonBuilder *r = c->reply;
    bson_begin_array(r, "databases");
    int64_t total = 0;
    for (size_t i = 0; i < count; i++) {
        int64_t size = (int64_t)env_db_file_size(c->srv->env, names[i]);
        BsonBuilder e;
        bson_builder_init(&e);
        bson_append_string(&e, "name", names[i]);
        if (!name_only) {
            bson_append_int64(&e, "sizeOnDisk", size);
            bson_append_bool(&e, "empty", false);
        }
        BsonDoc entry = {0};
        if (bson_builder_finish(&e, &entry) == NOSQLITE_OK &&
            (m == NULL || matcher_matches(m, entry.data, entry.len))) {
            bson_append_document(r, NULL, entry.data, entry.len);
            total += size;
        }
        bson_doc_free(&entry);
        bson_builder_free(&e);
    }
    bson_end(r);
    if (!name_only) {
        bson_append_int64(r, "totalSize", total);
        bson_append_int64(r, "totalSizeMb", total / (1024 * 1024));
    }
    env_free_names(names, count);
    matcher_free(m);
    return NOSQLITE_OK;
}

static void id_index_spec(BsonBuilder *b, const char *key) {
    bson_begin_document(b, key);
    bson_append_int32(b, "v", 2);
    bson_begin_document(b, "key");
    bson_append_int32(b, "_id", 1);
    bson_end(b);
    bson_append_string(b, "name", "_id_");
    bson_end(b);
}

static int cmd_list_collections(CmdCtx *c) {
    BsonValue filter;
    Matcher *m = NULL;
    if (cmd_get(c, "filter", &filter) && filter.type == BSON_TYPE_DOCUMENT) {
        int rc = matcher_compile(filter.v.doc.data, filter.v.doc.len, &m, c->err);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    bool name_only = cmd_get_bool(c, "nameOnly", false);
    Database *db = NULL;
    int rc = cmd_database(c, false, &db);
    if (rc != NOSQLITE_OK) {
        matcher_free(m);
        return rc;
    }
    char ns[128];
    snprintf(ns, sizeof(ns), "%s.$cmd.listCollections", c->db);
    ServerCursor *cur = cursor_new(CURSOR_DOCS, c->db, "$cmd.listCollections", ns);
    if (cur == NULL) {
        matcher_free(m);
        return ns_error_from_rc(c->err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    for (size_t i = 0; db != NULL && i < db_collection_count(db) && rc == NOSQLITE_OK; i++) {
        Collection *coll = db_collection_at(db, i);
        BsonBuilder e;
        bson_builder_init(&e);
        bson_append_string(&e, "name", collection_name(coll));
        bson_append_string(&e, "type", "collection");
        if (!name_only) {
            bson_begin_document(&e, "options");
            bson_end(&e);
            bson_begin_document(&e, "info");
            bson_append_bool(&e, "readOnly", false);
            bson_append_binary(&e, "uuid", BSON_SUBTYPE_UUID, collection_uuid(coll), 16);
            bson_end(&e);
            id_index_spec(&e, "idIndex");
        }
        BsonDoc entry = {0};
        rc = bson_builder_finish(&e, &entry);
        bson_builder_free(&e);
        if (rc == NOSQLITE_OK && (m == NULL || matcher_matches(m, entry.data, entry.len))) {
            rc = doclist_add(&cur->docs, &entry);
        }
        bson_doc_free(&entry);
    }
    matcher_free(m);
    if (rc != NOSQLITE_OK) {
        cursor_free(cur);
        return ns_error_from_rc(c->err, rc);
    }
    int64_t batch = -1;
    BsonValue opts, bs;
    if (cmd_get(c, "cursor", &opts) && opts.type == BSON_TYPE_DOCUMENT &&
        bson_find(opts.v.doc.data, opts.v.doc.len, "batchSize", &bs) && !bson_as_int64(&bs, &batch)) {
        batch = -1;
    }
    rc = cmd_cursor_reply(c, cur, NULL, batch, true, false);
    if (rc == NOSQLITE_OK) {
        bson_append_string(c->reply, "ns", ns);
        bson_end(c->reply);
    }
    return rc;
}

static bool known_option(const char *key) {
    static const char *const ignored[] = {"$db", "lsid", "$clusterTime", "$readPreference", "writeConcern",
                                          "readConcern", "comment", "maxTimeMS", "apiVersion", "apiStrict",
                                          "apiDeprecationErrors", "txnNumber", "autocommit", "$audit",
                                          "validationLevel", "validationAction"};
    for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        if (strcmp(key, ignored[i]) == 0) {
            return true;
        }
    }
    return false;
}

static int cmd_create(CmdCtx *c) {
    const char *name;
    int rc = cmd_collection_name(c, &name);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    BsonIter it;
    bson_iter_init(&it, c->cmd, c->len);
    bson_iter_next(&it); /* the command itself */
    while (bson_iter_next(&it)) {
        if (known_option(it.key)) {
            continue;
        }
        if ((strcmp(it.key, "capped") == 0 || strcmp(it.key, "validator") == 0) && !bson_is_truthy(&it.value) &&
            it.value.type != BSON_TYPE_DOCUMENT) {
            continue;
        }
        if (strcmp(it.key, "validator") == 0 && it.value.type == BSON_TYPE_DOCUMENT &&
            bson_is_empty(it.value.v.doc.data, it.value.v.doc.len)) {
            continue;
        }
        return cmd_error(c, MONGO_COMMAND_NOT_SUPPORTED, "the '%s' option of create is not supported by noSqlite", it.key);
    }
    Database *db = NULL;
    rc = cmd_database(c, true, &db);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (db_get_collection(db, name) != NULL) {
        return cmd_error(c, MONGO_NAMESPACE_EXISTS, "Collection %s.%s already exists.", c->db, name);
    }
    return db_create_collection(db, name, NULL, c->err);
}

static int cmd_drop(CmdCtx *c) {
    const char *name;
    int rc = cmd_collection_name(c, &name);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    Database *db = NULL;
    rc = cmd_database(c, false, &db);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    Collection *coll = db != NULL ? db_get_collection(db, name) : NULL;
    if (coll == NULL) {
        return cmd_error(c, MONGO_NAMESPACE_NOT_FOUND, "ns not found");
    }
    int32_t nindexes = (int32_t)collection_index_count(coll) + 1;
    cursors_drop_ns(&c->srv->cursors, c->db, name);
    rc = db_drop_collection(db, name, c->err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    char ns[300];
    snprintf(ns, sizeof(ns), "%s.%s", c->db, name);
    bson_append_int32(c->reply, "nIndexesWas", nindexes);
    bson_append_string(c->reply, "ns", ns);
    return NOSQLITE_OK;
}

static int cmd_drop_database(CmdCtx *c) {
    cursors_drop_ns(&c->srv->cursors, c->db, NULL);
    int rc = env_drop_db(c->srv->env, c->db, c->err);
    if (rc == NOSQLITE_ERR_NOT_FOUND) {
        ns_error_clear(c->err);
        rc = NOSQLITE_OK;
    }
    if (rc == NOSQLITE_OK) {
        bson_append_string(c->reply, "dropped", c->db);
    }
    return rc;
}

static int scale_of(CmdCtx *c, int64_t *scale) {
    *scale = 1;
    BsonValue v;
    if (cmd_get(c, "scale", &v)) {
        if (!bson_as_int64(&v, scale) || *scale < 1) {
            return cmd_error(c, MONGO_BAD_VALUE, "Scale factor must be greater than zero");
        }
    }
    return NOSQLITE_OK;
}

static int cmd_coll_stats(CmdCtx *c) {
    const char *name;
    int64_t scale;
    int rc = cmd_collection_name(c, &name);
    if (rc == NOSQLITE_OK) {
        rc = scale_of(c, &scale);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    Database *db = NULL;
    rc = cmd_database(c, false, &db);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    Collection *coll = db != NULL ? db_get_collection(db, name) : NULL;
    if (coll == NULL) {
        return cmd_error(c, MONGO_NAMESPACE_NOT_FOUND, "Collection [%s.%s] not found.", c->db, name);
    }
    BsonBuilder *r = c->reply;
    char ns[300];
    snprintf(ns, sizeof(ns), "%s.%s", c->db, name);
    uint64_t count = collection_count(coll), size = collection_data_size(coll), storage = collection_storage_size(coll);
    uint64_t id_size = count * 48u, index_size = id_size;
    for (size_t i = 0; i < collection_index_count(coll); i++) {
        index_size += sindex_entry_count(collection_index_at(coll, i)) * 64u;
    }
    bson_append_string(r, "ns", ns);
    bson_append_int64(r, "size", (int64_t)(size / (uint64_t)scale));
    bson_append_int64(r, "count", (int64_t)count);
    if (count > 0) {
        bson_append_int64(r, "avgObjSize", (int64_t)(size / count));
    }
    bson_append_int64(r, "storageSize", (int64_t)(storage / (uint64_t)scale));
    bson_append_int64(r, "freeStorageSize", 0);
    bson_append_bool(r, "capped", false);
    bson_append_int32(r, "nindexes", (int32_t)collection_index_count(coll) + 1);
    bson_begin_document(r, "indexDetails");
    bson_end(r);
    bson_begin_array(r, "indexBuilds");
    bson_end(r);
    bson_append_int64(r, "totalIndexSize", (int64_t)(index_size / (uint64_t)scale));
    bson_append_int64(r, "totalSize", (int64_t)((storage + index_size) / (uint64_t)scale));
    bson_begin_document(r, "indexSizes");
    bson_append_int64(r, "_id_", (int64_t)(id_size / (uint64_t)scale));
    for (size_t i = 0; i < collection_index_count(coll); i++) {
        SecondaryIndex *si = collection_index_at(coll, i);
        bson_append_int64(r, sindex_spec(si)->name, (int64_t)(sindex_entry_count(si) * 64u / (uint64_t)scale));
    }
    bson_end(r);
    bson_append_int64(r, "scaleFactor", scale);
    return NOSQLITE_OK;
}

static int cmd_db_stats(CmdCtx *c) {
    int64_t scale;
    int rc = scale_of(c, &scale);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    Database *db = NULL;
    rc = cmd_database(c, false, &db);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    DbStats s;
    memset(&s, 0, sizeof(s));
    if (db != NULL) {
        db_stats(db, &s);
    }
    BsonBuilder *r = c->reply;
    uint64_t sc = (uint64_t)scale;
    bson_append_string(r, "db", c->db);
    bson_append_int64(r, "collections", (int64_t)s.collections);
    bson_append_int64(r, "views", 0);
    bson_append_int64(r, "objects", (int64_t)s.objects);
    bson_append_double(r, "avgObjSize", s.objects ? (double)s.data_size / (double)s.objects : 0.0);
    bson_append_int64(r, "dataSize", (int64_t)(s.data_size / sc));
    bson_append_int64(r, "storageSize", (int64_t)(s.storage_size / sc));
    bson_append_int64(r, "indexes", (int64_t)s.indexes);
    bson_append_int64(r, "indexSize", (int64_t)(s.index_size / sc));
    bson_append_int64(r, "totalSize", (int64_t)((s.file_size + s.index_size) / sc));
    bson_append_int64(r, "scaleFactor", scale);
    bson_append_int64(r, "fsUsedSize", (int64_t)(s.file_size / sc));
    bson_append_int64(r, "fsTotalSize", (int64_t)(s.file_size / sc));
    return NOSQLITE_OK;
}

/* Per-collection timings are not tracked: Compass's performance view just
 * shows no hot collections. */
static int cmd_top(CmdCtx *c) {
    bson_begin_document(c->reply, "totals");
    bson_append_string(c->reply, "note", "all times in microseconds");
    bson_end(c->reply);
    return NOSQLITE_OK;
}

static int cmd_repl_set_get_status(CmdCtx *c) {
    return cmd_error(c, MONGO_NO_REPLICATION_ENABLED, "not running with --replSet");
}

static int cmd_explain(CmdCtx *c) {
    return cmd_error(c, MONGO_NOT_IMPLEMENTED, "explain is not supported by noSqlite");
}

static int cmd_fsync(CmdCtx *c) {
    int rc = env_sync(c->srv->env);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(c->err, rc);
    }
    bson_append_int32(c->reply, "numFiles", 1);
    return NOSQLITE_OK;
}

/* ======================================================================== */
/* registry                                                                 */
/* ======================================================================== */

static const CmdDef COMMANDS[] = {
    /* handshake and diagnostics */
    {"hello", cmd_hello, CMD_NO_LOCK},
    {"isMaster", cmd_hello, CMD_NO_LOCK},
    {"ismaster", cmd_hello, CMD_NO_LOCK},
    {"ping", cmd_ping, CMD_NO_LOCK},
    {"buildInfo", cmd_build_info, CMD_NO_LOCK},
    {"buildinfo", cmd_build_info, CMD_NO_LOCK},
    {"whatsmyuri", cmd_whats_my_uri, CMD_NO_LOCK},
    {"getLog", cmd_get_log, CMD_NO_LOCK | CMD_ADMIN_ONLY},
    {"hostInfo", cmd_host_info, CMD_NO_LOCK},
    {"getCmdLineOpts", cmd_get_cmd_line_opts, CMD_NO_LOCK | CMD_ADMIN_ONLY},
    {"connectionStatus", cmd_connection_status, CMD_NO_LOCK},
    {"getParameter", cmd_get_parameter, CMD_NO_LOCK | CMD_ADMIN_ONLY},
    {"serverStatus", cmd_server_status, 0},
    {"top", cmd_top, CMD_NO_LOCK | CMD_ADMIN_ONLY},
    {"replSetGetStatus", cmd_repl_set_get_status, CMD_NO_LOCK | CMD_ADMIN_ONLY},
    {"explain", cmd_explain, CMD_NO_LOCK},
    /* sessions, authentication, transactions */
    {"endSessions", cmd_sessions, CMD_NO_LOCK},
    {"killSessions", cmd_sessions, CMD_NO_LOCK},
    {"killAllSessions", cmd_sessions, CMD_NO_LOCK},
    {"killAllSessionsByPattern", cmd_sessions, CMD_NO_LOCK},
    {"refreshSessions", cmd_sessions, CMD_NO_LOCK},
    {"startSession", cmd_start_session, CMD_NO_LOCK},
    {"saslStart", cmd_auth, CMD_NO_LOCK},
    {"saslContinue", cmd_auth, CMD_NO_LOCK},
    {"authenticate", cmd_auth, CMD_NO_LOCK},
    {"logout", cmd_logout, CMD_NO_LOCK},
    {"commitTransaction", cmd_transaction, CMD_NO_LOCK},
    {"abortTransaction", cmd_transaction, CMD_NO_LOCK},
    /* administration */
    {"listDatabases", cmd_list_databases, CMD_ADMIN_ONLY},
    {"listCollections", cmd_list_collections, 0},
    {"create", cmd_create, CMD_WRITE},
    {"drop", cmd_drop, CMD_WRITE},
    {"dropDatabase", cmd_drop_database, CMD_WRITE},
    {"collStats", cmd_coll_stats, 0},
    {"dbStats", cmd_db_stats, 0},
    {"fsync", cmd_fsync, CMD_ADMIN_ONLY},
    /* data */
    {"insert", cmd_insert, CMD_WRITE},
    {"find", cmd_find, 0},
    {"getMore", cmd_get_more, 0},
    {"killCursors", cmd_kill_cursors, 0},
    {"update", cmd_update, CMD_WRITE},
    {"delete", cmd_delete, CMD_WRITE},
    {"count", cmd_count, 0},
    {"distinct", cmd_distinct, 0},
    {"findAndModify", cmd_find_and_modify, CMD_WRITE},
    {"findandmodify", cmd_find_and_modify, CMD_WRITE},
    {"aggregate", cmd_aggregate, 0},
    {"createIndexes", cmd_create_indexes, CMD_WRITE},
    {"listIndexes", cmd_list_indexes, 0},
    {"dropIndexes", cmd_drop_indexes, CMD_WRITE},
    {"deleteIndexes", cmd_drop_indexes, CMD_WRITE},
};

const CmdDef *commands_find(const char *name) {
    for (size_t i = 0; i < sizeof(COMMANDS) / sizeof(COMMANDS[0]); i++) {
        if (strcmp(COMMANDS[i].name, name) == 0) {
            return &COMMANDS[i];
        }
    }
    return NULL;
}
