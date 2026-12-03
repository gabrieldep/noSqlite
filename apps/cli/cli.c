#include "cli.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "bson/json.h"
#include "errors/error.h"
#include "errors/storage_error.h"
#include "platform/platform.h"
#include "query/aggregate.h"
#include "query/query.h"

#define MAX_TOKENS 64

typedef struct Args {
    int argc;
    char *argv[MAX_TOKENS];
} Args;

/* ---- helpers --------------------------------------------------------------- */

/* Splits a command line on spaces. JSON values ({...} and [...]) and quoted
 * strings are single tokens even when they contain spaces. */
static int tokenize(char *line, Args *a, FILE *err) {
    a->argc = 0;
    char *p = line;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        if (a->argc == MAX_TOKENS) {
            fputs("error: too many arguments\n", err);
            return -1;
        }
        size_t len;
        if (*p == '{' || *p == '[' || *p == '"') {
            len = json_value_length(p, strlen(p));
            if (len == 0) {
                fputs("error: unbalanced brackets or quotes\n", err);
                return -1;
            }
        } else {
            len = 0;
            while (p[len] && !isspace((unsigned char)p[len])) {
                len++;
            }
        }
        a->argv[a->argc++] = p;
        p += len;
        if (*p) {
            if (!isspace((unsigned char)*p)) {
                fputs("error: expected a space after a JSON value\n", err);
                return -1;
            }
            *p++ = '\0';
        }
    }
    return 0;
}

static void report(FILE *err, const char *what, int rc, const NsError *e) {
    if (e != NULL && e->code != 0 && e->msg[0] != '\0') {
        fprintf(err, "error: %s: %s\n", what, e->msg);
    } else {
        fprintf(err, "error: %s: %s\n", what, nosqlite_strerror(rc));
    }
}

static int parse_doc(const char *text, BsonDoc *out, FILE *err) {
    JsonError je;
    if (json_to_bson(text, strlen(text), out, &je) != NOSQLITE_OK) {
        fprintf(err, "error: invalid JSON at line %d, column %d: %s\n", je.line, je.column, je.message);
        return -1;
    }
    return 0;
}

/* Parses any JSON value (1, "a", {"$oid": ...}) by wrapping it as {"v": ...}. */
static int parse_value(const char *text, BsonDoc *holder, BsonValue *v, FILE *err) {
    size_t n = strlen(text);
    char *wrapped = malloc(n + 8);
    if (wrapped == NULL) {
        fputs("error: out of memory\n", err);
        return -1;
    }
    memcpy(wrapped, "{\"v\":", 5);
    memcpy(wrapped + 5, text, n);
    memcpy(wrapped + 5 + n, "}", 2);
    JsonError je;
    int rc = json_to_bson(wrapped, n + 6, holder, &je);
    free(wrapped);
    if (rc != NOSQLITE_OK) {
        fprintf(err, "error: invalid JSON value '%s': %s\n", text, je.message);
        return -1;
    }
    bson_find(holder->data, holder->len, "v", v);
    return 0;
}

static void print_doc(FILE *out, const uint8_t *doc, size_t len) {
    char *text = bson_to_json_string(doc, len, JSON_SPACED);
    if (text != NULL) {
        fputs(text, out);
        fputc('\n', out);
        free(text);
    }
}

static void print_value(FILE *out, const BsonValue *v) {
    Buf b;
    buf_init(&b);
    bson_value_to_json(&b, v, JSON_SPACED);
    const char *s = buf_cstr(&b);
    if (s != NULL) {
        fputs(s, out);
    }
    buf_free(&b);
}

static bool require_env(Cli *cli, FILE *err) {
    if (cli->env == NULL) {
        fputs("error: no data directory open (start with: nosqlite <dir> or nosqlite <file.nosqlite>)\n", err);
        return false;
    }
    return true;
}

/* Current database; created on first write when `create`. */
static Database *current_db(Cli *cli, bool create, FILE *err) {
    if (!require_env(cli, err)) {
        return NULL;
    }
    Database *db = NULL;
    NsError e;
    ns_error_clear(&e);
    int rc = env_get_db(cli->env, cli->db_name, create, &db, &e);
    if (rc == NOSQLITE_ERR_NOT_FOUND) {
        fprintf(err, "error: database '%s' does not exist yet\n", cli->db_name);
        return NULL;
    }
    if (rc != NOSQLITE_OK) {
        report(err, "cannot open database", rc, &e);
        return NULL;
    }
    return db;
}

static Collection *get_collection(Cli *cli, const char *name, bool create, FILE *err) {
    Database *db = current_db(cli, create, err);
    if (db == NULL) {
        return NULL;
    }
    Collection *c = db_get_collection(db, name);
    if (c == NULL && create) {
        NsError e;
        ns_error_clear(&e);
        int rc = db_create_collection(db, name, &c, &e);
        if (rc != NOSQLITE_OK) {
            report(err, "cannot create collection", rc, &e);
            return NULL;
        }
    }
    if (c == NULL) {
        fprintf(err, "error: collection '%s' not found in database '%s'\n", name, cli->db_name);
    }
    return c;
}

/* ---- commands ------------------------------------------------------------- */

typedef void (*CmdFn)(Cli *cli, Args *a, FILE *out, FILE *err);

typedef struct Command {
    const char *name;
    int min_args, max_args; /* arguments after the command name */
    const char *usage;
    const char *help;
    CmdFn fn;
} Command;

static void cmd_help(Cli *cli, Args *a, FILE *out, FILE *err);

static void cmd_use(Cli *cli, Args *a, FILE *out, FILE *err) {
    NsError e;
    ns_error_clear(&e);
    if (!env_valid_db_name(a->argv[1], &e)) {
        report(err, "use", NOSQLITE_ERR_INVALID_ARGUMENT, &e);
        return;
    }
    snprintf(cli->db_name, sizeof(cli->db_name), "%s", a->argv[1]);
    fprintf(out, "switched to db %s\n", cli->db_name);
}

static void cmd_db(Cli *cli, Args *a, FILE *out, FILE *err) {
    (void)a;
    (void)err;
    fprintf(out, "%s\n", cli->db_name);
}

static void cmd_show(Cli *cli, Args *a, FILE *out, FILE *err) {
    const char *what = a->argv[1];
    if (strcmp(what, "dbs") == 0 || strcmp(what, "databases") == 0) {
        if (!require_env(cli, err)) {
            return;
        }
        char **names = NULL;
        size_t count = 0;
        int rc = env_list_dbs(cli->env, &names, &count);
        if (rc != NOSQLITE_OK) {
            report(err, "show dbs", rc, NULL);
            return;
        }
        for (size_t i = 0; i < count; i++) {
            double kib = (double)env_db_file_size(cli->env, names[i]) / 1024.0;
            fprintf(out, "%-20s %10.2f KiB\n", names[i], kib);
        }
        env_free_names(names, count);
    } else if (strcmp(what, "collections") == 0 || strcmp(what, "tables") == 0) {
        Database *db = current_db(cli, false, err);
        if (db == NULL) {
            return;
        }
        for (size_t i = 0; i < db_collection_count(db); i++) {
            Collection *c = db_collection_at(db, i);
            fprintf(out, "%s (%llu)\n", collection_name(c), (unsigned long long)collection_count(c));
        }
    } else {
        fprintf(err, "error: show what? (dbs | collections)\n");
    }
}

static void cmd_create(Cli *cli, Args *a, FILE *out, FILE *err) {
    Database *db = current_db(cli, true, err);
    if (db == NULL) {
        return;
    }
    NsError e;
    ns_error_clear(&e);
    int rc = db_create_collection(db, a->argv[1], NULL, &e);
    if (rc != NOSQLITE_OK) {
        report(err, "cannot create collection", rc, &e);
        return;
    }
    fprintf(out, "created %s\n", a->argv[1]);
}

static void cmd_drop(Cli *cli, Args *a, FILE *out, FILE *err) {
    Database *db = current_db(cli, false, err);
    if (db == NULL) {
        return;
    }
    NsError e;
    ns_error_clear(&e);
    int rc = db_drop_collection(db, a->argv[1], &e);
    if (rc != NOSQLITE_OK) {
        report(err, "cannot drop collection", rc, &e);
        return;
    }
    fprintf(out, "dropped %s\n", a->argv[1]);
}

static void cmd_dropdb(Cli *cli, Args *a, FILE *out, FILE *err) {
    if (!require_env(cli, err)) {
        return;
    }
    const char *name = a->argc > 1 ? a->argv[1] : cli->db_name;
    NsError e;
    ns_error_clear(&e);
    int rc = env_drop_db(cli->env, name, &e);
    if (rc != NOSQLITE_OK) {
        report(err, "cannot drop database", rc, &e);
        return;
    }
    fprintf(out, "dropped database %s\n", name);
}

static void insert_one(Collection *c, const uint8_t *doc, size_t len, FILE *out, FILE *err) {
    BsonDoc id = {0};
    NsError e;
    ns_error_clear(&e);
    int rc = collection_insert(c, doc, len, &id, &e);
    if (rc != NOSQLITE_OK) {
        report(err, "insert failed", rc, &e);
        return;
    }
    BsonValue v;
    bson_find(id.data, id.len, "_id", &v);
    fputs("inserted ", out);
    print_value(out, &v);
    fputc('\n', out);
    bson_doc_free(&id);
}

static void cmd_insert(Cli *cli, Args *a, FILE *out, FILE *err) {
    BsonDoc doc = {0};
    bool is_array = false;
    JsonError je;
    if (json_to_bson_any(a->argv[2], strlen(a->argv[2]), &doc, &is_array, &je) != NOSQLITE_OK) {
        fprintf(err, "error: invalid JSON at line %d, column %d: %s\n", je.line, je.column, je.message);
        return;
    }
    Collection *c = get_collection(cli, a->argv[1], true, err);
    if (c != NULL) {
        if (!is_array) {
            insert_one(c, doc.data, doc.len, out, err);
        } else {
            BsonIter it;
            bson_iter_init(&it, doc.data, doc.len);
            while (bson_iter_next(&it)) {
                if (it.value.type != BSON_TYPE_DOCUMENT) {
                    fputs("error: insert expects an object or an array of objects\n", err);
                    break;
                }
                insert_one(c, it.value.v.doc.data, it.value.v.doc.len, out, err);
            }
        }
    }
    bson_doc_free(&doc);
}

static void cmd_get(Cli *cli, Args *a, FILE *out, FILE *err) {
    BsonDoc holder = {0};
    BsonValue id;
    if (parse_value(a->argv[2], &holder, &id, err) != 0) {
        return;
    }
    Collection *c = get_collection(cli, a->argv[1], false, err);
    if (c != NULL) {
        BsonDoc doc = {0};
        int rc = collection_find_by_id(c, &id, &doc);
        if (rc != NOSQLITE_OK) {
            report(err, "get failed", rc, NULL);
        } else {
            print_doc(out, doc.data, doc.len);
            bson_doc_free(&doc);
        }
    }
    bson_doc_free(&holder);
}

static void cmd_remove(Cli *cli, Args *a, FILE *out, FILE *err) {
    BsonDoc holder = {0};
    BsonValue id;
    if (parse_value(a->argv[2], &holder, &id, err) != 0) {
        return;
    }
    Collection *c = get_collection(cli, a->argv[1], false, err);
    if (c != NULL) {
        int rc = collection_delete_by_id(c, &id);
        if (rc != NOSQLITE_OK) {
            report(err, "remove failed", rc, NULL);
        } else {
            fputs("removed\n", out);
        }
    }
    bson_doc_free(&holder);
}

static int print_visitor(const uint8_t *doc, size_t len, void *ctx) {
    print_doc(ctx, doc, len);
    return 0;
}

static void cmd_list(Cli *cli, Args *a, FILE *out, FILE *err) {
    Collection *c = get_collection(cli, a->argv[1], false, err);
    if (c != NULL) {
        int rc = collection_scan(c, print_visitor, out);
        if (rc != NOSQLITE_OK) {
            report(err, "list failed", rc, NULL);
        }
    }
}

static void cmd_count(Cli *cli, Args *a, FILE *out, FILE *err) {
    BsonDoc filter = {0};
    if (a->argc > 2 && parse_doc(a->argv[2], &filter, err) != 0) {
        return;
    }
    Collection *c = get_collection(cli, a->argv[1], false, err);
    if (c != NULL) {
        int64_t n = 0;
        NsError e;
        ns_error_clear(&e);
        int rc = collection_count_matching(c, filter.data, filter.len, 0, 0, &n, &e);
        if (rc != NOSQLITE_OK) {
            report(err, "count failed", rc, &e);
        } else {
            fprintf(out, "%lld\n", (long long)n);
        }
    }
    bson_doc_free(&filter);
}

static bool parse_int_arg(const char *text, int64_t *out, FILE *err) {
    char *end;
    long long v = strtoll(text, &end, 10);
    if (*text == '\0' || *end != '\0') {
        fprintf(err, "error: expected a number, got '%s'\n", text);
        return false;
    }
    *out = v;
    return true;
}

/* find <coll> [filter] [sort <json>] [project <json>] [skip <n>] [limit <n>] [hint <index>] [explain] */
static void cmd_find(Cli *cli, Args *a, FILE *out, FILE *err) {
    BsonDoc filter = {0}, sort = {0}, proj = {0}, hint = {0};
    FindOptions o;
    memset(&o, 0, sizeof(o));
    bool explain = false;
    int i = 2;
    bool ok = true;
    if (i < a->argc && a->argv[i][0] == '{') {
        ok = parse_doc(a->argv[i++], &filter, err) == 0;
    }
    while (ok && i < a->argc) {
        const char *word = a->argv[i++];
        if (strcmp(word, "explain") == 0) {
            explain = true;
            continue;
        }
        if (i >= a->argc) {
            fprintf(err, "error: '%s' needs a value\n", word);
            ok = false;
            break;
        }
        const char *value = a->argv[i++];
        if (strcmp(word, "sort") == 0) {
            ok = parse_doc(value, &sort, err) == 0;
        } else if (strcmp(word, "project") == 0 || strcmp(word, "projection") == 0) {
            ok = parse_doc(value, &proj, err) == 0;
        } else if (strcmp(word, "skip") == 0) {
            ok = parse_int_arg(value, &o.skip, err);
        } else if (strcmp(word, "limit") == 0) {
            ok = parse_int_arg(value, &o.limit, err);
        } else if (strcmp(word, "hint") == 0) {
            BsonBuilder b;
            bson_builder_init(&b);
            bson_append_string(&b, "$hint", value);
            ok = bson_builder_finish(&b, &hint) == NOSQLITE_OK;
            bson_builder_free(&b);
        } else {
            fprintf(err, "error: unknown find option '%s' (sort, project, skip, limit, hint, explain)\n", word);
            ok = false;
        }
    }
    Collection *c = ok ? get_collection(cli, a->argv[1], false, err) : NULL;
    if (c != NULL) {
        o.filter = filter.data;
        o.filter_len = filter.len;
        o.sort = sort.data;
        o.sort_len = sort.len;
        o.projection = proj.data;
        o.projection_len = proj.len;
        o.hint = hint.data;
        o.hint_len = hint.len;
        FindCursor *cur = NULL;
        NsError e;
        ns_error_clear(&e);
        int rc = collection_find(c, &o, &cur, &e);
        if (rc != NOSQLITE_OK) {
            report(err, "find failed", rc, &e);
        } else {
            BsonDoc d;
            int r;
            size_t n = 0;
            while ((r = find_cursor_next(cur, c, &d, &e)) == 1) {
                print_doc(out, d.data, d.len);
                bson_doc_free(&d);
                n++;
            }
            if (r < 0) {
                report(err, "find failed", -r, &e);
            }
            if (explain) {
                const FindStats *s = find_cursor_stats(cur);
                fprintf(out, "-- %llu returned, %llu documents examined, %llu keys examined, %s\n",
                        (unsigned long long)n,
                        (unsigned long long)s->docs_examined, (unsigned long long)s->keys_examined,
                        s->index_used[0] ? s->index_used : "collection scan");
            }
            find_cursor_close(cur);
        }
    }
    bson_doc_free(&filter);
    bson_doc_free(&sort);
    bson_doc_free(&proj);
    bson_doc_free(&hint);
}

/* update <coll> <filter> <update> [multi] [upsert] */
static void cmd_update(Cli *cli, Args *a, FILE *out, FILE *err) {
    bool multi = false, upsert = false;
    for (int i = 4; i < a->argc; i++) {
        if (strcmp(a->argv[i], "multi") == 0) {
            multi = true;
        } else if (strcmp(a->argv[i], "upsert") == 0) {
            upsert = true;
        } else {
            fprintf(err, "error: unknown update option '%s' (multi, upsert)\n", a->argv[i]);
            return;
        }
    }
    BsonDoc filter = {0}, update = {0};
    if (parse_doc(a->argv[2], &filter, err) != 0 || parse_doc(a->argv[3], &update, err) != 0) {
        bson_doc_free(&filter);
        return;
    }
    Collection *c = get_collection(cli, a->argv[1], upsert, err);
    if (c != NULL) {
        UpdateResult r;
        NsError e;
        ns_error_clear(&e);
        int rc = collection_update(c, filter.data, filter.len, update.data, update.len, multi, upsert, &r, &e);
        if (rc != NOSQLITE_OK) {
            report(err, "update failed", rc, &e);
        } else {
            fprintf(out, "matched %lld, modified %lld", (long long)r.matched, (long long)r.modified);
            if (r.upserted) {
                BsonValue id;
                bson_find(r.upserted_id.data, r.upserted_id.len, "_id", &id);
                fputs(", upserted ", out);
                print_value(out, &id);
            }
            fputc('\n', out);
            update_result_free(&r);
        }
    }
    bson_doc_free(&filter);
    bson_doc_free(&update);
}

/* delete <coll> <filter> [one] */
static void cmd_delete(Cli *cli, Args *a, FILE *out, FILE *err) {
    int64_t limit = 0;
    if (a->argc == 4) {
        if (strcmp(a->argv[3], "one") != 0) {
            fprintf(err, "error: unknown delete option '%s' (one)\n", a->argv[3]);
            return;
        }
        limit = 1;
    }
    BsonDoc filter = {0};
    if (parse_doc(a->argv[2], &filter, err) != 0) {
        return;
    }
    Collection *c = get_collection(cli, a->argv[1], false, err);
    if (c != NULL) {
        int64_t n = 0;
        NsError e;
        ns_error_clear(&e);
        int rc = collection_delete(c, filter.data, filter.len, limit, &n, &e);
        if (rc != NOSQLITE_OK) {
            report(err, "delete failed", rc, &e);
        } else {
            fprintf(out, "deleted %lld\n", (long long)n);
        }
    }
    bson_doc_free(&filter);
}

/* distinct <coll> <field> [filter] */
static void cmd_distinct(Cli *cli, Args *a, FILE *out, FILE *err) {
    BsonDoc filter = {0};
    if (a->argc > 3 && parse_doc(a->argv[3], &filter, err) != 0) {
        return;
    }
    Collection *c = get_collection(cli, a->argv[1], false, err);
    if (c != NULL) {
        BsonDoc values = {0};
        NsError e;
        ns_error_clear(&e);
        int rc = collection_distinct(c, a->argv[2], filter.data, filter.len, &values, &e);
        if (rc != NOSQLITE_OK) {
            report(err, "distinct failed", rc, &e);
        } else {
            Buf b;
            buf_init(&b);
            bson_array_to_json(&b, values.data, values.len, JSON_SPACED);
            fprintf(out, "%s\n", buf_cstr(&b) != NULL ? buf_cstr(&b) : "");
            buf_free(&b);
            bson_doc_free(&values);
        }
    }
    bson_doc_free(&filter);
}

/* aggregate <coll> <pipeline> */
static void cmd_aggregate(Cli *cli, Args *a, FILE *out, FILE *err) {
    BsonDoc pipeline = {0};
    bool is_array = false;
    JsonError je;
    if (json_to_bson_any(a->argv[2], strlen(a->argv[2]), &pipeline, &is_array, &je) != NOSQLITE_OK || !is_array) {
        if (!is_array && pipeline.data != NULL) {
            fputs("error: the pipeline must be a JSON array of stages\n", err);
        } else {
            fprintf(err, "error: invalid JSON at line %d, column %d: %s\n", je.line, je.column, je.message);
        }
        bson_doc_free(&pipeline);
        return;
    }
    Database *db = current_db(cli, false, err);
    if (db != NULL) {
        DocList results = {0};
        NsError e;
        ns_error_clear(&e);
        int rc = aggregate_run(db_get_collection(db, a->argv[1]), pipeline.data, pipeline.len, NULL, &results, &e);
        if (rc != NOSQLITE_OK) {
            report(err, "aggregate failed", rc, &e);
        }
        for (size_t i = 0; i < results.n; i++) {
            print_doc(out, results.docs[i].data, results.docs[i].len);
        }
        doclist_free(&results);
    }
    bson_doc_free(&pipeline);
}

/* createIndex <coll> <keys> [unique] [sparse] [name <name>] */
static void cmd_create_index(Cli *cli, Args *a, FILE *out, FILE *err) {
    IndexSpec spec;
    memset(&spec, 0, sizeof(spec));
    char *name = NULL;
    for (int i = 3; i < a->argc; i++) {
        if (strcmp(a->argv[i], "unique") == 0) {
            spec.unique = true;
        } else if (strcmp(a->argv[i], "sparse") == 0) {
            spec.sparse = true;
        } else if (strcmp(a->argv[i], "name") == 0 && i + 1 < a->argc) {
            name = a->argv[++i];
        } else {
            fprintf(err, "error: unknown index option '%s' (unique, sparse, name <name>)\n", a->argv[i]);
            return;
        }
    }
    if (parse_doc(a->argv[2], &spec.key, err) != 0) {
        return;
    }
    char *generated = NULL;
    if (name == NULL && index_default_name(spec.key.data, spec.key.len, &generated) != NOSQLITE_OK) {
        bson_doc_free(&spec.key);
        fputs("error: out of memory\n", err);
        return;
    }
    spec.name = name != NULL ? name : generated;
    Collection *c = get_collection(cli, a->argv[1], true, err);
    if (c != NULL) {
        NsError e;
        ns_error_clear(&e);
        bool created = false;
        int rc = collection_create_index(c, &spec, &created, &e);
        if (rc != NOSQLITE_OK) {
            report(err, "createIndex failed", rc, &e);
        } else {
            fprintf(out, "%s %s\n", created ? "created index" : "index already exists:", spec.name);
        }
    }
    free(generated);
    bson_doc_free(&spec.key);
}

static void cmd_drop_index(Cli *cli, Args *a, FILE *out, FILE *err) {
    Collection *c = get_collection(cli, a->argv[1], false, err);
    if (c != NULL) {
        NsError e;
        ns_error_clear(&e);
        int rc = collection_drop_index(c, a->argv[2], &e);
        if (rc != NOSQLITE_OK) {
            report(err, "dropIndex failed", rc, &e);
        } else {
            fprintf(out, "dropped index %s\n", a->argv[2]);
        }
    }
}

static void cmd_indexes(Cli *cli, Args *a, FILE *out, FILE *err) {
    Collection *c = get_collection(cli, a->argv[1], false, err);
    if (c == NULL) {
        return;
    }
    fputs("_id_ { \"_id\": 1 } unique\n", out);
    for (size_t i = 0; i < collection_index_count(c); i++) {
        const IndexSpec *s = sindex_spec(collection_index_at(c, i));
        char *key = bson_to_json_string(s->key.data, s->key.len, JSON_SPACED);
        fprintf(out, "%s %s%s%s\n", s->name, key != NULL ? key : "", s->unique ? " unique" : "", s->sparse ? " sparse" : "");
        free(key);
    }
}

static const Command COMMANDS[] = {
    {"help", 0, 0, "help", "show this help", cmd_help},
    {"use", 1, 1, "use <db>", "switch the current database (created on first write)", cmd_use},
    {"db", 0, 0, "db", "print the current database", cmd_db},
    {"show", 1, 1, "show dbs | show collections", "list databases or collections", cmd_show},
    {"create", 1, 1, "create <coll>", "create a collection", cmd_create},
    {"drop", 1, 1, "drop <coll>", "drop a collection", cmd_drop},
    {"dropdb", 0, 1, "dropdb [db]", "drop the current (or the given) database", cmd_dropdb},
    {"insert", 2, 2, "insert <coll> <json>", "insert a document (or an array of documents)", cmd_insert},
    {"get", 2, 2, "get <coll> <id>", "fetch by _id, e.g. get users {\"$oid\":\"...\"} or get users 1", cmd_get},
    {"remove", 2, 2, "remove <coll> <id>", "delete by _id", cmd_remove},
    {"list", 1, 1, "list <coll>", "print every document", cmd_list},
    {"find", 1, 13, "find <coll> [filter] [sort|project|skip|limit|hint <v>] [explain]",
     "query documents", cmd_find},
    {"count", 1, 2, "count <coll> [filter]", "number of (matching) documents", cmd_count},
    {"update", 3, 5, "update <coll> <filter> <update> [multi] [upsert]", "update documents", cmd_update},
    {"delete", 2, 3, "delete <coll> <filter> [one]", "delete matching documents", cmd_delete},
    {"distinct", 2, 3, "distinct <coll> <field> [filter]", "distinct values of a field", cmd_distinct},
    {"aggregate", 2, 2, "aggregate <coll> <pipeline>", "run an aggregation pipeline", cmd_aggregate},
    {"createIndex", 2, 6, "createIndex <coll> <keys> [unique] [sparse] [name <n>]", "create an index",
     cmd_create_index},
    {"dropIndex", 2, 2, "dropIndex <coll> <name>", "drop an index (\"*\" drops all)", cmd_drop_index},
    {"indexes", 1, 1, "indexes <coll>", "list the indexes of a collection", cmd_indexes},
};

#define NCOMMANDS (sizeof(COMMANDS) / sizeof(COMMANDS[0]))

static void cmd_help(Cli *cli, Args *a, FILE *out, FILE *err) {
    (void)cli;
    (void)a;
    (void)err;
    fputs("Commands:\n", out);
    for (size_t i = 0; i < NCOMMANDS; i++) {
        fprintf(out, "  %-58s %s\n", COMMANDS[i].usage, COMMANDS[i].help);
    }
    fputs("  quit | exit                                                leave the shell\n"
          "Documents are (Extended) JSON: {\"nome\": \"ana\", \"tags\": [\"x\"], \"criado\": {\"$date\": "
          "\"2024-01-01T00:00:00Z\"}}\n",
          out);
}

/* ---- lifecycle -------------------------------------------------------------- */

void cli_init(Cli *cli) {
    cli->env = NULL;
    snprintf(cli->db_name, sizeof(cli->db_name), "test");
}

void cli_close(Cli *cli) {
    env_close(cli->env);
    cli->env = NULL;
}

int cli_open_dir(Cli *cli, const char *dir, FILE *err) {
    Env *env = NULL;
    int rc = env_open(dir, &env);
    if (rc == NOSQLITE_ERR_LOCKED) {
        fprintf(err, "error: data directory '%s' is in use by another process (nosqlited or nosqlite)\n", dir);
        return rc;
    }
    if (rc != NOSQLITE_OK) {
        fprintf(err, "error: cannot open data directory '%s': %s\n", dir, nosqlite_strerror(rc));
        return rc;
    }
    env_close(cli->env);
    cli->env = env;
    return NOSQLITE_OK;
}

int cli_open_file(Cli *cli, const char *path, FILE *err) {
    size_t n = strlen(path), el = strlen(NOSQLITE_FILE_EXTENSION);
    if (n <= el || strcmp(path + n - el, NOSQLITE_FILE_EXTENSION) != 0) {
        fprintf(err, "error: database files must end with %s: '%s'\n", NOSQLITE_FILE_EXTENSION, path);
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    char dir[4096];
    size_t dlen = (size_t)(base - path);
    if (dlen == 0) {
        snprintf(dir, sizeof(dir), ".");
    } else {
        snprintf(dir, sizeof(dir), "%.*s", (int)(dlen > 1 ? dlen - 1 : dlen), path);
    }
    char name[64];
    size_t name_len = strlen(base) - el;
    if (name_len >= sizeof(name)) {
        fprintf(err, "error: database name too long: '%s'\n", base);
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    memcpy(name, base, name_len);
    name[name_len] = '\0';
    NsError e;
    ns_error_clear(&e);
    if (!env_valid_db_name(name, &e)) {
        fprintf(err, "error: %s\n", e.msg);
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    int rc = cli_open_dir(cli, dir, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    Database *db = NULL;
    rc = env_get_db(cli->env, name, true, &db, &e);
    if (rc != NOSQLITE_OK) {
        fprintf(err, "error: cannot open '%s': %s\n", path, rc == NOSQLITE_ERR_LOCKED ? nosqlite_strerror(rc) : e.msg);
        cli_close(cli);
        return rc;
    }
    snprintf(cli->db_name, sizeof(cli->db_name), "%s", name);
    return NOSQLITE_OK;
}

int cli_execute(Cli *cli, const char *line, FILE *out, FILE *err) {
    size_t n = strlen(line);
    char *buf = malloc(n + 1);
    if (buf == NULL) {
        fputs("error: out of memory\n", err);
        return CLI_CONTINUE;
    }
    memcpy(buf, line, n + 1);
    Args a;
    int result = CLI_CONTINUE;
    if (tokenize(buf, &a, err) != 0 || a.argc == 0 || a.argv[0][0] == '#') {
        free(buf);
        return CLI_CONTINUE;
    }
    const char *cmd = a.argv[0];
    if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0) {
        result = CLI_QUIT;
    } else {
        const Command *found = NULL;
        for (size_t i = 0; i < NCOMMANDS; i++) {
            if (strcmp(COMMANDS[i].name, cmd) == 0) {
                found = &COMMANDS[i];
                break;
            }
        }
        if (found == NULL) {
            fprintf(err, "error: unknown command '%s' (try: help)\n", cmd);
        } else if (a.argc - 1 < found->min_args || a.argc - 1 > found->max_args) {
            fprintf(err, "usage: %s\n", found->usage);
        } else {
            found->fn(cli, &a, out, err);
        }
    }
    free(buf);
    return result;
}
