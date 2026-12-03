#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../bson/json.h"
#include "../errors/storage_error.h"
#include "../query/matcher.h"
#include "../query/update.h"
#include "server_internal.h"

/*
 * Data commands: CRUD, cursors, aggregation and indexes.
 *
 * Every handler checks the shape of its whole command before changing
 * anything, so a malformed batch fails as a unit (ok: 0) while errors of
 * individual statements become writeErrors (ok: 1), as in mongod. Options
 * noSqlite cannot honor (collations, arrayFilters, pipeline updates, ...)
 * fail with NotImplemented instead of being silently ignored.
 */

#define DEFAULT_BATCH_SIZE 101
#define MAX_WRITE_BATCH 100000
#define MAX_WRITE_ERROR_BYTES (1024u * 1024u) /* later errors get an empty errmsg */
#define MONGO_IDL_MISSING_FIELD 40414
#define MONGO_IDL_NEGATIVE 51024

typedef struct Span {
    const uint8_t *data;
    size_t len;
} Span;

/* ======================================================================== */
/* argument parsing                                                         */
/* ======================================================================== */

static int missing(CmdCtx *c, const char *where, const char *field) {
    return cmd_error(c, MONGO_IDL_MISSING_FIELD, "BSON field '%s.%s' is missing but a required field", where, field);
}

static int wrong_type(CmdCtx *c, const char *where, const char *field, const BsonValue *v, const char *expected) {
    return cmd_error(c, MONGO_TYPE_MISMATCH, "BSON field '%s.%s' is the wrong type '%s', expected type '%s'", where,
                     field, bson_type_name(v->type), expected);
}

static int not_supported(CmdCtx *c, const char *what) {
    return cmd_error(c, MONGO_NOT_IMPLEMENTED, "%s is not supported by noSqlite", what);
}

/* Document field of `doc`; absent or null leaves `out` empty. */
static int doc_arg(CmdCtx *c, const uint8_t *doc, size_t len, const char *where, const char *field, bool required,
                   Span *out) {
    out->data = NULL;
    out->len = 0;
    BsonValue v;
    if (!bson_find(doc, len, field, &v) || v.type == BSON_TYPE_NULL) {
        return required ? missing(c, where, field) : NOSQLITE_OK;
    }
    if (v.type != BSON_TYPE_DOCUMENT) {
        return wrong_type(c, where, field, &v, "object");
    }
    out->data = v.v.doc.data;
    out->len = v.v.doc.len;
    return NOSQLITE_OK;
}

static int64_t clamp_to_int64(double d) {
    if (isnan(d)) {
        return 0;
    }
    if (d >= 9.2e18) {
        return INT64_MAX;
    }
    if (d <= -9.2e18) {
        return INT64_MIN;
    }
    return (int64_t)d;
}

static int int_arg(CmdCtx *c, const uint8_t *doc, size_t len, const char *where, const char *field, int64_t def,
                   int64_t *out) {
    *out = def;
    BsonValue v;
    if (!bson_find(doc, len, field, &v) || v.type == BSON_TYPE_NULL) {
        return NOSQLITE_OK;
    }
    if (!bson_is_number(&v)) {
        return cmd_error(c, MONGO_TYPE_MISMATCH,
                         "BSON field '%s.%s' is the wrong type '%s', expected types '[long, int, decimal, double]'",
                         where, field, bson_type_name(v.type));
    }
    if (!bson_as_int64(&v, out)) {
        *out = clamp_to_int64(bson_as_double(&v));
    }
    return NOSQLITE_OK;
}

static int non_negative(CmdCtx *c, const char *field, int64_t v) {
    if (v < 0) {
        return cmd_error(c, MONGO_IDL_NEGATIVE, "BSON field '%s' value must be >= 0, actual value '%lld'", field,
                         (long long)v);
    }
    return NOSQLITE_OK;
}

static bool bool_arg(const uint8_t *doc, size_t len, const char *field, bool def) {
    BsonValue v;
    return bson_find(doc, len, field, &v) ? bson_is_truthy(&v) : def;
}

static bool non_empty_array(const uint8_t *doc, size_t len, const char *field) {
    BsonValue v;
    return bson_find(doc, len, field, &v) && v.type != BSON_TYPE_NULL &&
           !(v.type == BSON_TYPE_ARRAY && bson_is_empty(v.v.doc.data, v.v.doc.len));
}

/* Only the simple (binary) collation is available. */
static int check_collation(CmdCtx *c, const uint8_t *doc, size_t len) {
    BsonValue v, locale;
    if (!bson_find(doc, len, "collation", &v) || v.type == BSON_TYPE_NULL) {
        return NOSQLITE_OK;
    }
    if (v.type == BSON_TYPE_DOCUMENT && bson_find(v.v.doc.data, v.v.doc.len, "locale", &locale) &&
        locale.type == BSON_TYPE_STRING && strcmp(locale.v.str.data, "simple") == 0) {
        return NOSQLITE_OK;
    }
    return not_supported(c, "A collation other than {locale: \"simple\"}");
}

/* `let` variables are only useful with $expr, which is not available. */
static int check_let(CmdCtx *c) {
    BsonValue v;
    if (cmd_get(c, "let", &v) && v.type != BSON_TYPE_NULL) {
        return not_supported(c, "The 'let' option");
    }
    return NOSQLITE_OK;
}

static void append_count(BsonBuilder *b, const char *key, int64_t n) {
    if (n >= INT32_MIN && n <= INT32_MAX) {
        bson_append_int32(b, key, (int32_t)n);
    } else {
        bson_append_int64(b, key, n);
    }
}

static void count_ops(CmdCtx *c, int64_t *counter, int64_t n) {
    plat_mutex_lock(c->srv->mu);
    *counter += n;
    plat_mutex_unlock(c->srv->mu);
}

/* ======================================================================== */
/* collections and cursors                                                  */
/* ======================================================================== */

/* The collection, or NULL when it (or its database) does not exist. */
static int existing_collection(CmdCtx *c, const char *name, Collection **out) {
    *out = NULL;
    Database *db = NULL;
    int rc = cmd_database(c, false, &db);
    if (rc == NOSQLITE_OK && db != NULL) {
        *out = db_get_collection(db, name);
    }
    return rc;
}

/* The collection, created together with its database when missing. */
static int ensure_collection(CmdCtx *c, const char *name, Collection **out, bool *created, NsError *err) {
    if (created != NULL) {
        *created = false;
    }
    Database *db = NULL;
    int rc = env_get_db(c->srv->env, c->db, true, &db, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    *out = db_get_collection(db, name);
    if (*out != NULL) {
        return NOSQLITE_OK;
    }
    rc = db_create_collection(db, name, out, err);
    if (rc == NOSQLITE_OK && created != NULL) {
        *created = true;
    }
    return rc;
}

static void make_ns(char *out, size_t size, const char *db, const char *coll) {
    snprintf(out, size, "%s.%s", db, coll);
}

/* Sends a batch of `cur` and closes the cursor document with its ns. */
static int reply_cursor(CmdCtx *c, ServerCursor *cur, Collection *coll, int64_t batch, bool first, bool single) {
    char ns[300];
    snprintf(ns, sizeof(ns), "%s", cur->ns);
    int64_t registered = cur->id;
    int rc = cmd_cursor_reply(c, cur, coll, batch, first, single);
    if (rc != NOSQLITE_OK) {
        if (registered != 0) {
            cursors_remove(&c->srv->cursors, registered); /* mongod kills a cursor that failed */
        }
        return rc;
    }
    bson_append_string(c->reply, "ns", ns);
    bson_end(c->reply);
    return NOSQLITE_OK;
}

static void reply_empty_cursor(CmdCtx *c, const char *ns) {
    bson_begin_document(c->reply, "cursor");
    bson_begin_array(c->reply, "firstBatch");
    bson_end(c->reply);
    bson_append_int64(c->reply, "id", 0);
    bson_append_string(c->reply, "ns", ns);
    bson_end(c->reply);
}

static int validate_filter(const Span *filter, NsError *err) {
    Matcher *m = NULL;
    int rc = matcher_compile(filter->data, filter->len, &m, err);
    matcher_free(m);
    return rc;
}

/* ======================================================================== */
/* write batches                                                            */
/* ======================================================================== */

typedef struct WriteErrors {
    BsonBuilder b; /* the array */
    int64_t count;
} WriteErrors;

static void write_errors_init(WriteErrors *w) {
    bson_builder_init(&w->b);
    w->b.is_array[0] = 1;
    w->count = 0;
}

static void write_error_add(WriteErrors *w, int64_t index, int rc, NsError *e) {
    if (e->code == 0) {
        ns_error_from_rc(e, rc);
    }
    bool full = bson_builder_size(&w->b) >= MAX_WRITE_ERROR_BYTES;
    bson_begin_document(&w->b, NULL);
    append_count(&w->b, "index", index);
    bson_append_int32(&w->b, "code", e->code);
    if (!full && e->details_len > 0) {
        BsonIter it;
        bson_iter_init(&it, e->details, e->details_len);
        while (bson_iter_next(&it)) {
            bson_append_iter(&w->b, &it);
        }
    }
    bson_append_string(&w->b, "errmsg", full ? "" : e->msg);
    bson_end(&w->b);
    w->count++;
}

/* Appends writeErrors when there are any; frees the builder. */
static int write_errors_finish(CmdCtx *c, WriteErrors *w) {
    int rc = NOSQLITE_OK;
    if (w->count > 0) {
        BsonDoc arr = {0};
        rc = bson_builder_finish(&w->b, &arr);
        if (rc == NOSQLITE_OK) {
            bson_append_array(c->reply, "writeErrors", arr.data, arr.len);
        }
        bson_doc_free(&arr);
    }
    bson_builder_free(&w->b);
    return rc == NOSQLITE_OK ? NOSQLITE_OK : ns_error_from_rc(c->err, rc);
}

/* The statements array of insert/update/delete: 1..100000 documents. */
static int write_batch(CmdCtx *c, const char *field, BsonValue *out) {
    if (!cmd_get(c, field, out)) {
        return missing(c, c->name, field);
    }
    if (out->type != BSON_TYPE_ARRAY) {
        return wrong_type(c, c->name, field, out, "array");
    }
    uint32_t n = bson_count_keys(out->v.doc.data, out->v.doc.len);
    if (n == 0 || n > MAX_WRITE_BATCH) {
        return cmd_error(c, MONGO_INVALID_LENGTH, "Write batch sizes must be between 1 and %d. Got %u operations.",
                         MAX_WRITE_BATCH, (unsigned)n);
    }
    BsonIter it;
    bson_iter_init_value(&it, out);
    while (bson_iter_next(&it)) {
        if (it.value.type != BSON_TYPE_DOCUMENT) {
            return cmd_error(c, MONGO_TYPE_MISMATCH, "BSON field '%s.%s.%s' is the wrong type '%s', expected type 'object'",
                             c->name, field, it.key, bson_type_name(it.value.type));
        }
    }
    return NOSQLITE_OK;
}

/* ======================================================================== */
/* insert                                                                   */
/* ======================================================================== */

int cmd_insert(CmdCtx *c) {
    const char *name;
    BsonValue docs;
    int rc = cmd_collection_name(c, &name);
    if (rc == NOSQLITE_OK) {
        rc = write_batch(c, "documents", &docs);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    bool ordered = cmd_get_bool(c, "ordered", true);
    Collection *coll = NULL;
    rc = ensure_collection(c, name, &coll, NULL, c->err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    WriteErrors w;
    write_errors_init(&w);
    int64_t inserted = 0, index = 0;
    BsonIter it;
    bson_iter_init_value(&it, &docs);
    while (bson_iter_next(&it)) {
        NsError e;
        ns_error_clear(&e);
        int r = collection_insert(coll, it.value.v.doc.data, it.value.v.doc.len, NULL, &e);
        if (r == NOSQLITE_OK) {
            inserted++;
        } else {
            write_error_add(&w, index, r, &e);
            if (ordered) {
                break;
            }
        }
        index++;
    }
    count_ops(c, &c->srv->counters.insert, inserted);
    append_count(c->reply, "n", inserted);
    return write_errors_finish(c, &w);
}

/* ======================================================================== */
/* find, getMore, killCursors                                               */
/* ======================================================================== */

static int check_find_options(CmdCtx *c) {
    if (cmd_get_bool(c, "tailable", false) || cmd_get_bool(c, "awaitData", false)) {
        return cmd_error(c, MONGO_BAD_VALUE,
                         "error processing query: tailable cursor requested on non capped collection "
                         "(noSqlite has no capped collections)");
    }
    if (cmd_get_bool(c, "returnKey", false)) {
        return not_supported(c, "returnKey");
    }
    if (cmd_get_bool(c, "showRecordId", false)) {
        return not_supported(c, "showRecordId");
    }
    BsonValue v;
    if (cmd_get(c, "min", &v) && v.type == BSON_TYPE_DOCUMENT && !bson_is_empty(v.v.doc.data, v.v.doc.len)) {
        return not_supported(c, "The 'min' option of find");
    }
    if (cmd_get(c, "max", &v) && v.type == BSON_TYPE_DOCUMENT && !bson_is_empty(v.v.doc.data, v.v.doc.len)) {
        return not_supported(c, "The 'max' option of find");
    }
    int rc = check_collation(c, c->cmd, c->len);
    return rc != NOSQLITE_OK ? rc : check_let(c);
}

/* hint: "name" or {key pattern} becomes the {"$hint": ...} document of FindOptions. */
static int hint_arg(CmdCtx *c, BsonDoc *out) {
    out->data = NULL;
    out->len = 0;
    BsonValue v;
    if (!cmd_get(c, "hint", &v) || v.type == BSON_TYPE_NULL) {
        return NOSQLITE_OK;
    }
    if (v.type == BSON_TYPE_DOCUMENT && bson_is_empty(v.v.doc.data, v.v.doc.len)) {
        return NOSQLITE_OK;
    }
    if (v.type != BSON_TYPE_STRING && v.type != BSON_TYPE_DOCUMENT) {
        return cmd_error(c, MONGO_FAILED_TO_PARSE, "hint must be a string or an object, not %s", bson_type_name(v.type));
    }
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_value(&b, "$hint", &v);
    int rc = bson_builder_finish(&b, out);
    bson_builder_free(&b);
    return rc == NOSQLITE_OK ? NOSQLITE_OK : ns_error_from_rc(c->err, rc);
}

int cmd_find(CmdCtx *c) {
    const char *name;
    Span filter, sort, proj;
    int64_t skip = 0, limit = 0, batch = DEFAULT_BATCH_SIZE;
    int rc = cmd_collection_name(c, &name);
    if (rc == NOSQLITE_OK) {
        rc = doc_arg(c, c->cmd, c->len, "find", "filter", false, &filter);
    }
    if (rc == NOSQLITE_OK) {
        rc = doc_arg(c, c->cmd, c->len, "find", "sort", false, &sort);
    }
    if (rc == NOSQLITE_OK) {
        rc = doc_arg(c, c->cmd, c->len, "find", "projection", false, &proj);
    }
    if (rc == NOSQLITE_OK) {
        rc = int_arg(c, c->cmd, c->len, "find", "skip", 0, &skip);
    }
    if (rc == NOSQLITE_OK) {
        rc = int_arg(c, c->cmd, c->len, "find", "limit", 0, &limit);
    }
    if (rc == NOSQLITE_OK) {
        rc = int_arg(c, c->cmd, c->len, "find", "batchSize", DEFAULT_BATCH_SIZE, &batch);
    }
    if (rc == NOSQLITE_OK) {
        rc = non_negative(c, "skip", skip);
    }
    if (rc == NOSQLITE_OK) {
        rc = non_negative(c, "batchSize", batch);
    }
    if (rc == NOSQLITE_OK) {
        rc = check_find_options(c);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    bool single = cmd_get_bool(c, "singleBatch", false);
    if (limit < 0) { /* legacy convention: a negative limit returns a single batch */
        limit = limit == INT64_MIN ? INT64_MAX : -limit;
        single = true;
    }
    char ns[300];
    make_ns(ns, sizeof(ns), c->db, name);
    Collection *coll = NULL;
    rc = existing_collection(c, name, &coll);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (coll == NULL) {
        rc = validate_filter(&filter, c->err);
        if (rc == NOSQLITE_OK) {
            reply_empty_cursor(c, ns);
        }
        return rc;
    }
    BsonDoc hint = {0};
    rc = hint_arg(c, &hint);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    FindOptions o = {.filter = filter.data,
                     .filter_len = filter.len,
                     .sort = sort.data,
                     .sort_len = sort.len,
                     .projection = proj.data,
                     .projection_len = proj.len,
                     .skip = skip,
                     .limit = limit,
                     .hint = hint.data,
                     .hint_len = hint.len};
    FindCursor *fc = NULL;
    rc = collection_find(coll, &o, &fc, c->err);
    bson_doc_free(&hint);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    ServerCursor *cur = cursor_new(CURSOR_FIND, c->db, name, ns);
    if (cur == NULL) {
        find_cursor_close(fc);
        return ns_error_from_rc(c->err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    cur->find = fc;
    return reply_cursor(c, cur, coll, batch, true, single);
}

int cmd_get_more(CmdCtx *c) {
    int64_t id;
    if (!bson_is_number(&c->arg) || !bson_as_int64(&c->arg, &id)) {
        return cmd_error(c, MONGO_TYPE_MISMATCH, "BSON field 'getMore.getMore' is the wrong type '%s', expected type 'long'",
                         bson_type_name(c->arg.type));
    }
    BsonValue coll_name;
    if (!cmd_get(c, "collection", &coll_name)) {
        return missing(c, "getMore", "collection");
    }
    if (coll_name.type != BSON_TYPE_STRING) {
        return wrong_type(c, "getMore", "collection", &coll_name, "string");
    }
    int64_t batch = 0;
    int rc = int_arg(c, c->cmd, c->len, "getMore", "batchSize", 0, &batch);
    if (rc == NOSQLITE_OK) {
        rc = non_negative(c, "batchSize", batch);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    ServerCursor *cur = cursors_get(&c->srv->cursors, id);
    if (cur == NULL) {
        return cmd_error(c, MONGO_CURSOR_NOT_FOUND, "cursor id %lld not found", (long long)id);
    }
    if (strcmp(cur->db, c->db) != 0 || strcmp(cur->coll, coll_name.v.str.data) != 0) {
        return cmd_error(c, MONGO_UNAUTHORIZED,
                         "Requested getMore on namespace '%s.%s', but cursor belongs to a different namespace %s", c->db,
                         coll_name.v.str.data, cur->ns);
    }
    Collection *coll = NULL;
    if (cur->kind == CURSOR_FIND) {
        rc = existing_collection(c, cur->coll, &coll);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    return reply_cursor(c, cur, coll, batch > 0 ? batch : -1, false, false);
}

int cmd_kill_cursors(CmdCtx *c) {
    if (c->arg.type != BSON_TYPE_STRING) {
        return wrong_type(c, "killCursors", "killCursors", &c->arg, "string");
    }
    const char *coll = c->arg.v.str.data;
    BsonValue ids;
    if (!cmd_get(c, "cursors", &ids)) {
        return missing(c, "killCursors", "cursors");
    }
    if (ids.type != BSON_TYPE_ARRAY) {
        return wrong_type(c, "killCursors", "cursors", &ids, "array");
    }
    BsonIter it;
    bson_iter_init_value(&it, &ids);
    while (bson_iter_next(&it)) {
        int64_t id;
        if (!bson_is_number(&it.value) || !bson_as_int64(&it.value, &id)) {
            return cmd_error(c, MONGO_TYPE_MISMATCH,
                             "BSON field 'killCursors.cursors.%s' is the wrong type '%s', expected type 'long'", it.key,
                             bson_type_name(it.value.type));
        }
    }
    BsonBuilder not_found;
    bson_builder_init(&not_found);
    not_found.is_array[0] = 1;
    BsonBuilder *r = c->reply;
    bson_begin_array(r, "cursorsKilled");
    bson_iter_init_value(&it, &ids);
    while (bson_iter_next(&it)) {
        int64_t id = 0;
        bson_as_int64(&it.value, &id);
        ServerCursor *cur = cursors_get(&c->srv->cursors, id);
        if (cur != NULL && strcmp(cur->db, c->db) == 0 && strcmp(cur->coll, coll) == 0) {
            cursors_remove(&c->srv->cursors, id);
            bson_append_int64(r, NULL, id);
        } else {
            bson_append_int64(&not_found, NULL, id);
        }
    }
    bson_end(r);
    BsonDoc nf = {0};
    int rc = bson_builder_finish(&not_found, &nf);
    bson_builder_free(&not_found);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(c->err, rc);
    }
    bson_append_array(r, "cursorsNotFound", nf.data, nf.len);
    bson_doc_free(&nf);
    bson_begin_array(r, "cursorsAlive");
    bson_end(r);
    bson_begin_array(r, "cursorsUnknown");
    bson_end(r);
    return NOSQLITE_OK;
}

/* ======================================================================== */
/* update and delete                                                        */
/* ======================================================================== */

typedef struct UpdateStmt {
    Span q, u;
    bool upsert, multi;
} UpdateStmt;

static int parse_update(CmdCtx *c, const BsonValue *st, UpdateStmt *out) {
    const uint8_t *d = st->v.doc.data;
    size_t n = st->v.doc.len;
    int rc = doc_arg(c, d, n, "update.updates", "q", true, &out->q);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    BsonValue u;
    if (!bson_find(d, n, "u", &u)) {
        return missing(c, "update.updates", "u");
    }
    if (u.type == BSON_TYPE_ARRAY) {
        return not_supported(c, "Pipeline-style updates (an array in 'u')");
    }
    if (u.type != BSON_TYPE_DOCUMENT) {
        return wrong_type(c, "update.updates", "u", &u, "object");
    }
    out->u.data = u.v.doc.data;
    out->u.len = u.v.doc.len;
    if (non_empty_array(d, n, "arrayFilters")) {
        return not_supported(c, "arrayFilters");
    }
    out->upsert = bool_arg(d, n, "upsert", false);
    out->multi = bool_arg(d, n, "multi", false);
    return check_collation(c, d, n);
}

static int validate_update(const UpdateStmt *st, NsError *err) {
    Update *u = NULL;
    int rc = validate_filter(&st->q, err);
    if (rc == NOSQLITE_OK) {
        rc = update_compile(st->u.data, st->u.len, &u, err);
    }
    update_free(u);
    return rc;
}

int cmd_update(CmdCtx *c) {
    const char *name;
    BsonValue stmts;
    int rc = cmd_collection_name(c, &name);
    if (rc == NOSQLITE_OK) {
        rc = write_batch(c, "updates", &stmts);
    }
    if (rc == NOSQLITE_OK) {
        rc = check_let(c);
    }
    BsonIter it;
    UpdateStmt st;
    bson_iter_init_value(&it, &stmts);
    while (rc == NOSQLITE_OK && bson_iter_next(&it)) {
        rc = parse_update(c, &it.value, &st);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    bool ordered = cmd_get_bool(c, "ordered", true);
    Collection *coll = NULL;
    rc = existing_collection(c, name, &coll);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    WriteErrors w;
    write_errors_init(&w);
    BsonBuilder upserted;
    bson_builder_init(&upserted);
    upserted.is_array[0] = 1;
    int64_t matched = 0, modified = 0, nupserted = 0, index = 0;
    bson_iter_init_value(&it, &stmts);
    while (bson_iter_next(&it)) {
        parse_update(c, &it.value, &st); /* validated above */
        NsError e;
        ns_error_clear(&e);
        UpdateResult res;
        memset(&res, 0, sizeof(res));
        int r = NOSQLITE_OK;
        if (coll == NULL && st.upsert) {
            r = ensure_collection(c, name, &coll, NULL, &e);
        }
        if (r == NOSQLITE_OK) {
            r = coll != NULL ? collection_update(coll, st.q.data, st.q.len, st.u.data, st.u.len, st.multi, st.upsert,
                                                 &res, &e)
                             : validate_update(&st, &e);
        }
        if (r == NOSQLITE_OK) {
            matched += res.matched;
            modified += res.modified;
            BsonValue id;
            if (res.upserted && bson_find(res.upserted_id.data, res.upserted_id.len, "_id", &id)) {
                bson_begin_document(&upserted, NULL);
                append_count(&upserted, "index", index);
                bson_append_value(&upserted, "_id", &id);
                bson_end(&upserted);
                nupserted++;
            }
        } else {
            write_error_add(&w, index, r, &e);
        }
        update_result_free(&res);
        index++;
        if (r != NOSQLITE_OK && ordered) {
            break;
        }
    }
    count_ops(c, &c->srv->counters.update, index);
    append_count(c->reply, "n", matched + nupserted);
    append_count(c->reply, "nModified", modified);
    if (nupserted > 0) {
        BsonDoc arr = {0};
        rc = bson_builder_finish(&upserted, &arr);
        if (rc == NOSQLITE_OK) {
            bson_append_array(c->reply, "upserted", arr.data, arr.len);
        }
        bson_doc_free(&arr);
    }
    bson_builder_free(&upserted);
    if (rc != NOSQLITE_OK) {
        bson_builder_free(&w.b);
        return ns_error_from_rc(c->err, rc);
    }
    return write_errors_finish(c, &w);
}

typedef struct DeleteStmt {
    Span q;
    int64_t limit;
} DeleteStmt;

static int parse_delete(CmdCtx *c, const BsonValue *st, DeleteStmt *out) {
    const uint8_t *d = st->v.doc.data;
    size_t n = st->v.doc.len;
    int rc = doc_arg(c, d, n, "delete.deletes", "q", true, &out->q);
    BsonValue v;
    if (rc == NOSQLITE_OK && !bson_find(d, n, "limit", &v)) {
        rc = missing(c, "delete.deletes", "limit");
    }
    if (rc == NOSQLITE_OK) {
        rc = int_arg(c, d, n, "delete.deletes", "limit", 0, &out->limit);
    }
    if (rc == NOSQLITE_OK && out->limit != 0 && out->limit != 1) {
        rc = cmd_error(c, MONGO_FAILED_TO_PARSE, "The limit field in delete objects must be 0 or 1. Got %lld",
                       (long long)out->limit);
    }
    return rc != NOSQLITE_OK ? rc : check_collation(c, d, n);
}

int cmd_delete(CmdCtx *c) {
    const char *name;
    BsonValue stmts;
    int rc = cmd_collection_name(c, &name);
    if (rc == NOSQLITE_OK) {
        rc = write_batch(c, "deletes", &stmts);
    }
    if (rc == NOSQLITE_OK) {
        rc = check_let(c);
    }
    BsonIter it;
    DeleteStmt st;
    bson_iter_init_value(&it, &stmts);
    while (rc == NOSQLITE_OK && bson_iter_next(&it)) {
        rc = parse_delete(c, &it.value, &st);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    bool ordered = cmd_get_bool(c, "ordered", true);
    Collection *coll = NULL;
    rc = existing_collection(c, name, &coll);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    WriteErrors w;
    write_errors_init(&w);
    int64_t deleted = 0, index = 0;
    bson_iter_init_value(&it, &stmts);
    while (bson_iter_next(&it)) {
        parse_delete(c, &it.value, &st);
        NsError e;
        ns_error_clear(&e);
        int64_t n = 0;
        int r = coll != NULL ? collection_delete(coll, st.q.data, st.q.len, st.limit, &n, &e) : validate_filter(&st.q, &e);
        deleted += n;
        if (r != NOSQLITE_OK) {
            write_error_add(&w, index, r, &e);
        }
        index++;
        if (r != NOSQLITE_OK && ordered) {
            break;
        }
    }
    count_ops(c, &c->srv->counters.del, index);
    append_count(c->reply, "n", deleted);
    return write_errors_finish(c, &w);
}

/* ======================================================================== */
/* count, distinct, findAndModify                                           */
/* ======================================================================== */

int cmd_count(CmdCtx *c) {
    const char *name;
    Span query;
    int64_t skip = 0, limit = 0;
    int rc = cmd_collection_name(c, &name);
    if (rc == NOSQLITE_OK) {
        rc = doc_arg(c, c->cmd, c->len, "count", "query", false, &query);
    }
    if (rc == NOSQLITE_OK) {
        rc = int_arg(c, c->cmd, c->len, "count", "skip", 0, &skip);
    }
    if (rc == NOSQLITE_OK) {
        rc = int_arg(c, c->cmd, c->len, "count", "limit", 0, &limit);
    }
    if (rc == NOSQLITE_OK) {
        rc = non_negative(c, "skip", skip);
    }
    if (rc == NOSQLITE_OK) {
        rc = check_collation(c, c->cmd, c->len);
    }
    Collection *coll = NULL;
    if (rc == NOSQLITE_OK) {
        rc = existing_collection(c, name, &coll);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    int64_t n = 0;
    rc = coll != NULL ? collection_count_matching(coll, query.data, query.len, skip, limit, &n, c->err)
                      : validate_filter(&query, c->err);
    if (rc == NOSQLITE_OK) {
        append_count(c->reply, "n", n);
    }
    return rc;
}

int cmd_distinct(CmdCtx *c) {
    const char *name;
    Span query;
    BsonValue key;
    int rc = cmd_collection_name(c, &name);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (!cmd_get(c, "key", &key)) {
        return missing(c, "distinct", "key");
    }
    if (key.type != BSON_TYPE_STRING) {
        return wrong_type(c, "distinct", "key", &key, "string");
    }
    rc = doc_arg(c, c->cmd, c->len, "distinct", "query", false, &query);
    if (rc == NOSQLITE_OK) {
        rc = check_collation(c, c->cmd, c->len);
    }
    Collection *coll = NULL;
    if (rc == NOSQLITE_OK) {
        rc = existing_collection(c, name, &coll);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (coll == NULL) {
        rc = validate_filter(&query, c->err);
        if (rc == NOSQLITE_OK) {
            bson_begin_array(c->reply, "values");
            bson_end(c->reply);
        }
        return rc;
    }
    BsonDoc values = {0};
    rc = collection_distinct(coll, key.v.str.data, query.data, query.len, &values, c->err);
    if (rc == NOSQLITE_OK) {
        bson_append_array(c->reply, "values", values.data, values.len);
    }
    bson_doc_free(&values);
    return rc;
}

int cmd_find_and_modify(CmdCtx *c) {
    const char *name;
    Span query, sort, fields, update = {NULL, 0};
    int rc = cmd_collection_name(c, &name);
    if (rc == NOSQLITE_OK) {
        rc = doc_arg(c, c->cmd, c->len, "findAndModify", "query", false, &query);
    }
    if (rc == NOSQLITE_OK) {
        rc = doc_arg(c, c->cmd, c->len, "findAndModify", "sort", false, &sort);
    }
    if (rc == NOSQLITE_OK) {
        rc = doc_arg(c, c->cmd, c->len, "findAndModify", "fields", false, &fields);
    }
    BsonValue u;
    if (rc == NOSQLITE_OK && cmd_get(c, "update", &u) && u.type != BSON_TYPE_NULL) {
        if (u.type == BSON_TYPE_ARRAY) {
            rc = not_supported(c, "Pipeline-style updates (an array in 'update')");
        } else if (u.type != BSON_TYPE_DOCUMENT) {
            rc = wrong_type(c, "findAndModify", "update", &u, "object");
        } else {
            update.data = u.v.doc.data;
            update.len = u.v.doc.len;
        }
    }
    if (rc == NOSQLITE_OK && non_empty_array(c->cmd, c->len, "arrayFilters")) {
        rc = not_supported(c, "arrayFilters");
    }
    if (rc == NOSQLITE_OK) {
        rc = check_collation(c, c->cmd, c->len);
    }
    if (rc == NOSQLITE_OK) {
        rc = check_let(c);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    FindAndModifyOptions o = {.query = query.data,
                              .query_len = query.len,
                              .sort = sort.data,
                              .sort_len = sort.len,
                              .update = update.data,
                              .update_len = update.len,
                              .fields = fields.data,
                              .fields_len = fields.len,
                              .remove = cmd_get_bool(c, "remove", false),
                              .return_new = cmd_get_bool(c, "new", false),
                              .upsert = cmd_get_bool(c, "upsert", false)};
    if (o.remove && o.update != NULL) {
        return cmd_error(c, MONGO_FAILED_TO_PARSE, "Cannot specify both an update and remove=true");
    }
    if (!o.remove && o.update == NULL) {
        return cmd_error(c, MONGO_FAILED_TO_PARSE, "Either an update or remove=true must be specified");
    }
    Collection *coll = NULL;
    rc = existing_collection(c, name, &coll);
    if (rc == NOSQLITE_OK && coll == NULL && o.upsert && !o.remove) {
        rc = ensure_collection(c, name, &coll, NULL, c->err);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    FindAndModifyResult res;
    memset(&res, 0, sizeof(res));
    rc = coll != NULL ? collection_find_and_modify(coll, &o, &res, c->err) : validate_filter(&query, c->err);
    if (rc != NOSQLITE_OK) {
        find_and_modify_result_free(&res);
        return rc;
    }
    BsonBuilder *r = c->reply;
    bson_begin_document(r, "lastErrorObject");
    append_count(r, "n", res.n);
    if (!o.remove) {
        bson_append_bool(r, "updatedExisting", res.updated_existing);
        BsonValue id;
        if (res.upserted && bson_find(res.upserted_id.data, res.upserted_id.len, "_id", &id)) {
            bson_append_value(r, "upserted", &id);
        }
    }
    bson_end(r);
    if (res.value.data != NULL) {
        bson_append_document(r, "value", res.value.data, res.value.len);
    } else {
        bson_append_null(r, "value");
    }
    find_and_modify_result_free(&res);
    return NOSQLITE_OK;
}

/* ======================================================================== */
/* aggregate                                                                */
/* ======================================================================== */

/* $currentOp: noSqlite does not track running operations, so the stage
 * yields nothing; the rest of the pipeline is still checked and run. */
static int current_op(CmdCtx *c, const BsonValue *pipeline, int64_t batch) {
    if (strcmp(c->db, "admin") != 0) {
        return cmd_error(c, MONGO_INVALID_NAMESPACE,
                         "$currentOp must be run against the 'admin' database with {aggregate: 1}");
    }
    BsonBuilder rest;
    bson_builder_init(&rest);
    rest.is_array[0] = 1;
    BsonIter it;
    bson_iter_init_value(&it, pipeline);
    bson_iter_next(&it); /* $currentOp itself */
    while (bson_iter_next(&it)) {
        bson_append_value(&rest, NULL, &it.value);
    }
    BsonDoc stages = {0};
    int rc = bson_builder_finish(&rest, &stages);
    bson_builder_free(&rest);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(c->err, rc);
    }
    char ns[100];
    snprintf(ns, sizeof(ns), "%s.$cmd.aggregate", c->db);
    ServerCursor *cur = cursor_new(CURSOR_DOCS, c->db, "$cmd.aggregate", ns);
    if (cur == NULL) {
        bson_doc_free(&stages);
        return ns_error_from_rc(c->err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    AggOptions opts = {.host = c->srv->host_port};
    rc = aggregate_run(NULL, stages.data, stages.len, &opts, &cur->docs, c->err);
    bson_doc_free(&stages);
    if (rc != NOSQLITE_OK) {
        cursor_free(cur);
        return rc;
    }
    return reply_cursor(c, cur, NULL, batch, true, false);
}

/* {aggregate: 1} runs database-level stages; only $currentOp exists here. */
static int database_aggregate(CmdCtx *c, const BsonValue *pipeline, int64_t batch) {
    static const char *const db_stages[] = {"$listLocalSessions", "$documents", "$changeStream", "$queryStats",
                                            "$listSessions"};
    BsonIter it;
    bson_iter_init_value(&it, pipeline);
    if (!bson_iter_next(&it) || it.value.type != BSON_TYPE_DOCUMENT) {
        return cmd_error(c, MONGO_INVALID_NAMESPACE, "{aggregate: 1} is not valid for an empty pipeline.");
    }
    const char *stage = bson_first_key(it.value.v.doc.data, it.value.v.doc.len);
    if (stage == NULL) {
        stage = "";
    }
    if (strcmp(stage, "$currentOp") == 0) {
        return current_op(c, pipeline, batch);
    }
    for (size_t i = 0; i < sizeof(db_stages) / sizeof(db_stages[0]); i++) {
        if (strcmp(stage, db_stages[i]) == 0) {
            return cmd_error(c, MONGO_UNRECOGNIZED_PIPELINE_STAGE, "%s is not supported by noSqlite", stage);
        }
    }
    return cmd_error(c, MONGO_INVALID_NAMESPACE, "{aggregate: 1} is not valid for '%s'; a collection is required.", stage);
}

int cmd_aggregate(CmdCtx *c) {
    const char *name = NULL;
    bool db_level = bson_is_number(&c->arg) && bson_as_double(&c->arg) == 1.0;
    int rc = db_level ? NOSQLITE_OK : cmd_collection_name(c, &name);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    BsonValue pipeline;
    if (!cmd_get(c, "pipeline", &pipeline)) {
        return missing(c, "aggregate", "pipeline");
    }
    if (pipeline.type != BSON_TYPE_ARRAY) {
        return wrong_type(c, "aggregate", "pipeline", &pipeline, "array");
    }
    if (cmd_get_bool(c, "explain", false)) {
        return not_supported(c, "explain");
    }
    BsonValue cv;
    if (!cmd_get(c, "cursor", &cv)) {
        return cmd_error(c, MONGO_FAILED_TO_PARSE,
                         "The 'cursor' option is required, except for aggregate with the explain argument");
    }
    Span cursor_opts;
    int64_t batch = DEFAULT_BATCH_SIZE;
    rc = doc_arg(c, c->cmd, c->len, "aggregate", "cursor", true, &cursor_opts);
    if (rc == NOSQLITE_OK) {
        rc = int_arg(c, cursor_opts.data, cursor_opts.len, "aggregate.cursor", "batchSize", DEFAULT_BATCH_SIZE, &batch);
    }
    if (rc == NOSQLITE_OK) {
        rc = non_negative(c, "batchSize", batch);
    }
    if (rc == NOSQLITE_OK) {
        rc = check_collation(c, c->cmd, c->len);
    }
    if (rc == NOSQLITE_OK) {
        rc = check_let(c);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (db_level) {
        return database_aggregate(c, &pipeline, batch);
    }
    Collection *coll = NULL;
    rc = existing_collection(c, name, &coll);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    char ns[300];
    make_ns(ns, sizeof(ns), c->db, name);
    ServerCursor *cur = cursor_new(CURSOR_DOCS, c->db, name, ns);
    if (cur == NULL) {
        return ns_error_from_rc(c->err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    AggOptions opts = {.host = c->srv->host_port};
    rc = aggregate_run(coll, pipeline.v.doc.data, pipeline.v.doc.len, &opts, &cur->docs, c->err);
    if (rc != NOSQLITE_OK) {
        cursor_free(cur);
        return rc;
    }
    return reply_cursor(c, cur, NULL, batch, true, false);
}

/* ======================================================================== */
/* indexes                                                                  */
/* ======================================================================== */

static bool in_list(const char *key, const char *const *list, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (strcmp(key, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* One element of createIndexes.indexes. On success the caller frees *out. */
static int parse_index_spec(CmdCtx *c, const BsonValue *v, IndexSpec *out) {
    static const char *const ignored[] = {"v", "background", "ns", "dropDups", "storageEngine", "commitQuorum"};
    static const char *const unsupported[] = {
        "partialFilterExpression", "expireAfterSeconds", "collation",           "wildcardProjection",
        "weights",                 "default_language",   "language_override",   "textIndexVersion",
        "2dsphereIndexVersion",    "bits",               "min",                 "max",
        "bucketSize",              "clustered",          "prepareUnique",       "columnstoreProjection"};
    memset(out, 0, sizeof(*out));
    const char *name = NULL;
    Span key = {NULL, 0};
    BsonIter it;
    bson_iter_init_value(&it, v);
    while (bson_iter_next(&it)) {
        if (strcmp(it.key, "key") == 0) {
            if (it.value.type != BSON_TYPE_DOCUMENT) {
                return wrong_type(c, "createIndexes.indexes", "key", &it.value, "object");
            }
            key.data = it.value.v.doc.data;
            key.len = it.value.v.doc.len;
        } else if (strcmp(it.key, "name") == 0) {
            if (it.value.type != BSON_TYPE_STRING) {
                return wrong_type(c, "createIndexes.indexes", "name", &it.value, "string");
            }
            name = it.value.v.str.data;
        } else if (strcmp(it.key, "unique") == 0) {
            out->unique = bson_is_truthy(&it.value);
        } else if (strcmp(it.key, "sparse") == 0) {
            out->sparse = bson_is_truthy(&it.value);
        } else if (strcmp(it.key, "hidden") == 0) {
            if (bson_is_truthy(&it.value)) {
                return not_supported(c, "The index option 'hidden'");
            }
        } else if (in_list(it.key, ignored, sizeof(ignored) / sizeof(ignored[0]))) {
            continue;
        } else if (in_list(it.key, unsupported, sizeof(unsupported) / sizeof(unsupported[0]))) {
            char what[96];
            snprintf(what, sizeof(what), "The index option '%s'", it.key);
            return not_supported(c, what);
        } else {
            return cmd_error(c, MONGO_INVALID_INDEX_SPEC_OPTION, "The field '%s' is not valid for an index specification.",
                             it.key);
        }
    }
    if (key.data == NULL) {
        return cmd_error(c, MONGO_FAILED_TO_PARSE, "The 'key' field is a required property of an index specification");
    }
    int rc = bson_doc_copy(&out->key, key.data, key.len);
    if (rc == NOSQLITE_OK) {
        if (name != NULL) {
            size_t n = strlen(name) + 1;
            out->name = malloc(n);
            if (out->name != NULL) {
                memcpy(out->name, name, n);
            } else {
                rc = NOSQLITE_ERR_OUT_OF_MEMORY;
            }
        } else {
            rc = index_default_name(key.data, key.len, &out->name);
        }
    }
    if (rc != NOSQLITE_OK) {
        index_spec_free(out);
        return ns_error_from_rc(c->err, rc);
    }
    return NOSQLITE_OK;
}

int cmd_create_indexes(CmdCtx *c) {
    const char *name;
    int rc = cmd_collection_name(c, &name);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    BsonValue list;
    if (!cmd_get(c, "indexes", &list)) {
        return missing(c, "createIndexes", "indexes");
    }
    if (list.type != BSON_TYPE_ARRAY) {
        return wrong_type(c, "createIndexes", "indexes", &list, "array");
    }
    uint32_t n = bson_count_keys(list.v.doc.data, list.v.doc.len);
    if (n == 0) {
        return cmd_error(c, MONGO_BAD_VALUE, "Must specify at least one index to create");
    }
    IndexSpec *specs = calloc(n, sizeof(IndexSpec));
    if (specs == NULL) {
        return ns_error_from_rc(c->err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    uint32_t parsed = 0;
    BsonIter it;
    bson_iter_init_value(&it, &list);
    while (rc == NOSQLITE_OK && bson_iter_next(&it) && parsed < n) {
        if (it.value.type != BSON_TYPE_DOCUMENT) {
            rc = cmd_error(c, MONGO_TYPE_MISMATCH,
                           "BSON field 'createIndexes.indexes.%s' is the wrong type '%s', expected type 'object'", it.key,
                           bson_type_name(it.value.type));
        } else {
            rc = parse_index_spec(c, &it.value, &specs[parsed]);
            if (rc == NOSQLITE_OK) {
                parsed++;
            }
        }
    }
    Collection *coll = NULL;
    bool created_coll = false;
    if (rc == NOSQLITE_OK) {
        rc = ensure_collection(c, name, &coll, &created_coll, c->err);
    }
    int64_t before = 0;
    if (rc == NOSQLITE_OK) {
        before = (int64_t)collection_index_count(coll) + 1;
    }
    for (uint32_t i = 0; rc == NOSQLITE_OK && i < parsed; i++) {
        rc = collection_create_index(coll, &specs[i], NULL, c->err);
    }
    for (uint32_t i = 0; i < parsed; i++) {
        index_spec_free(&specs[i]);
    }
    free(specs);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    int64_t after = (int64_t)collection_index_count(coll) + 1;
    BsonBuilder *r = c->reply;
    append_count(r, "numIndexesBefore", before);
    append_count(r, "numIndexesAfter", after);
    bson_append_bool(r, "createdCollectionAutomatically", created_coll);
    if (before == after) {
        bson_append_string(r, "note", "all indexes already exist");
    }
    return NOSQLITE_OK;
}

static void append_index_spec(BsonBuilder *b, const IndexSpec *s) {
    bson_append_int32(b, "v", 2);
    bson_append_document(b, "key", s->key.data, s->key.len);
    bson_append_string(b, "name", s->name);
    if (s->unique) {
        bson_append_bool(b, "unique", true);
    }
    if (s->sparse) {
        bson_append_bool(b, "sparse", true);
    }
}

static const uint8_t ID_KEY[] = {14, 0, 0, 0, 0x10, '_', 'i', 'd', 0, 1, 0, 0, 0, 0}; /* {_id: 1} */

int cmd_list_indexes(CmdCtx *c) {
    const char *name;
    Span cursor_opts;
    int64_t batch = -1;
    int rc = cmd_collection_name(c, &name);
    if (rc == NOSQLITE_OK) {
        rc = doc_arg(c, c->cmd, c->len, "listIndexes", "cursor", false, &cursor_opts);
    }
    if (rc == NOSQLITE_OK && cursor_opts.data != NULL) {
        rc = int_arg(c, cursor_opts.data, cursor_opts.len, "listIndexes.cursor", "batchSize", -1, &batch);
    }
    Collection *coll = NULL;
    if (rc == NOSQLITE_OK) {
        rc = existing_collection(c, name, &coll);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (coll == NULL) {
        return cmd_error(c, MONGO_NAMESPACE_NOT_FOUND, "ns does not exist: %s.%s", c->db, name);
    }
    char ns[300];
    make_ns(ns, sizeof(ns), c->db, name);
    ServerCursor *cur = cursor_new(CURSOR_DOCS, c->db, name, ns);
    if (cur == NULL) {
        return ns_error_from_rc(c->err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    size_t n = collection_index_count(coll);
    for (size_t i = 0; rc == NOSQLITE_OK && i <= n; i++) {
        IndexSpec id_spec = {.name = "_id_", .key = {.data = (uint8_t *)ID_KEY, .len = sizeof(ID_KEY)}};
        BsonBuilder b;
        bson_builder_init(&b);
        append_index_spec(&b, i == 0 ? &id_spec : sindex_spec(collection_index_at(coll, i - 1)));
        BsonDoc entry = {0};
        rc = bson_builder_finish(&b, &entry);
        bson_builder_free(&b);
        if (rc == NOSQLITE_OK) {
            rc = doclist_add(&cur->docs, &entry);
        }
        bson_doc_free(&entry);
    }
    if (rc != NOSQLITE_OK) {
        cursor_free(cur);
        return ns_error_from_rc(c->err, rc);
    }
    return reply_cursor(c, cur, NULL, batch, true, false);
}

static bool is_id_key(const uint8_t *key, size_t len) {
    const char *first = bson_first_key(key, len);
    return first != NULL && strcmp(first, "_id") == 0 && bson_count_keys(key, len) == 1;
}

/* Name of the secondary index with this key pattern, or NULL. */
static const char *index_with_key(Collection *coll, const uint8_t *key, size_t len) {
    for (size_t i = 0; i < collection_index_count(coll); i++) {
        const IndexSpec *s = sindex_spec(collection_index_at(coll, i));
        if (bson_compare_docs(s->key.data, s->key.len, key, len) == 0) {
            return s->name;
        }
    }
    return NULL;
}

int cmd_drop_indexes(CmdCtx *c) {
    const char *name;
    int rc = cmd_collection_name(c, &name);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    BsonValue index;
    if (!cmd_get(c, "index", &index)) {
        return missing(c, c->name, "index");
    }
    if (index.type != BSON_TYPE_STRING && index.type != BSON_TYPE_DOCUMENT && index.type != BSON_TYPE_ARRAY) {
        return cmd_error(c, MONGO_TYPE_MISMATCH, "BSON field '%s.index' is the wrong type '%s', expected types '[string, object, array]'",
                         c->name, bson_type_name(index.type));
    }
    Collection *coll = NULL;
    rc = existing_collection(c, name, &coll);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (coll == NULL) {
        return cmd_error(c, MONGO_NAMESPACE_NOT_FOUND, "ns not found %s.%s", c->db, name);
    }
    int64_t was = (int64_t)collection_index_count(coll) + 1;
    bool all = false;
    if (index.type == BSON_TYPE_STRING) {
        all = strcmp(index.v.str.data, "*") == 0;
        rc = collection_drop_index(coll, index.v.str.data, c->err);
    } else if (index.type == BSON_TYPE_DOCUMENT) {
        if (is_id_key(index.v.doc.data, index.v.doc.len)) {
            return cmd_error(c, MONGO_INVALID_OPTIONS, "cannot drop _id index");
        }
        const char *found = index_with_key(coll, index.v.doc.data, index.v.doc.len);
        if (found == NULL) {
            char *text = bson_to_json_string(index.v.doc.data, index.v.doc.len, JSON_SPACED);
            rc = cmd_error(c, MONGO_INDEX_NOT_FOUND, "can't find index with key: %s", text != NULL ? text : "?");
            free(text);
            return rc;
        }
        char copy[256];
        snprintf(copy, sizeof(copy), "%s", found);
        rc = collection_drop_index(coll, copy, c->err);
    } else {
        /* Every name must exist before anything is dropped. */
        BsonIter it;
        bson_iter_init_value(&it, &index);
        while (bson_iter_next(&it)) {
            if (it.value.type != BSON_TYPE_STRING) {
                return cmd_error(c, MONGO_TYPE_MISMATCH, "dropIndexes: index names must be strings, found %s",
                                 bson_type_name(it.value.type));
            }
            if (strcmp(it.value.v.str.data, "_id_") == 0) {
                return cmd_error(c, MONGO_INVALID_OPTIONS, "cannot drop _id index");
            }
            if (collection_find_index(coll, it.value.v.str.data) == NULL) {
                return cmd_error(c, MONGO_INDEX_NOT_FOUND, "index not found with name [%s]", it.value.v.str.data);
            }
        }
        bson_iter_init_value(&it, &index);
        while (rc == NOSQLITE_OK && bson_iter_next(&it)) {
            rc = collection_drop_index(coll, it.value.v.str.data, c->err);
        }
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    append_count(c->reply, "nIndexesWas", was);
    if (all) {
        bson_append_string(c->reply, "msg", "non-_id indexes dropped for collection");
    }
    return NOSQLITE_OK;
}
