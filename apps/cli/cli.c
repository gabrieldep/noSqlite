#include "cli.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "errors/storage_error.h"

#define MAX_TOKENS 64
#define MAX_LINE 4096

/* ---- value parsing ---------------------------------------------------- */

static int looks_numeric(const char *s) {
    int digits = 0;
    for (const char *p = s; *p; p++) {
        if (isdigit((unsigned char)*p)) {
            digits++;
        } else if (!strchr("+-.eE", *p)) {
            return 0;
        }
    }
    return digits > 0;
}

int cli_add_field(DocBuilder *b, const char *key, const char *text) {
    size_t len = strlen(text);

    if (len >= 2 && text[0] == '"' && text[len - 1] == '"') {
        char *inner = malloc(len - 1);
        if (inner == NULL) {
            return NOSQLITE_ERR_OUT_OF_MEMORY;
        }
        memcpy(inner, text + 1, len - 2);
        inner[len - 2] = '\0';
        int rc = doc_builder_add_string(b, key, inner);
        free(inner);
        return rc;
    }
    if (strcmp(text, "null") == 0) {
        return doc_builder_add_null(b, key);
    }
    if (strcmp(text, "true") == 0) {
        return doc_builder_add_bool(b, key, true);
    }
    if (strcmp(text, "false") == 0) {
        return doc_builder_add_bool(b, key, false);
    }

    Uuid uuid;
    if (uuid_parse(text, &uuid)) {
        return doc_builder_add_uuid(b, key, &uuid);
    }

    if (looks_numeric(text)) {
        char *end;
        errno = 0;
        long long n = strtoll(text, &end, 10);
        if (*end == '\0' && errno == 0) {
            if (n >= INT32_MIN && n <= INT32_MAX) {
                return doc_builder_add_int32(b, key, (int32_t)n);
            }
            return doc_builder_add_int64(b, key, (int64_t)n);
        }
        errno = 0;
        double d = strtod(text, &end);
        if (*end == '\0' && errno == 0) {
            return doc_builder_add_double(b, key, d);
        }
    }
    return doc_builder_add_string(b, key, text);
}

/* ---- tokenizer -------------------------------------------------------- */

/* Splits on whitespace; double quotes group characters (and are kept so the
 * value parser can tell strings from other types). Modifies `line`. */
static int tokenize(char *line, char **tokens, int max, int *count) {
    int n = 0;
    char *p = line;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        if (n == max) {
            return NOSQLITE_ERR_INVALID_ARGUMENT;
        }
        tokens[n++] = p;
        int in_quotes = 0;
        while (*p && (in_quotes || !isspace((unsigned char)*p))) {
            if (*p == '"') {
                in_quotes = !in_quotes;
            }
            p++;
        }
        if (in_quotes) {
            return NOSQLITE_ERR_INVALID_ARGUMENT;
        }
        if (*p) {
            *p++ = '\0';
        }
    }
    *count = n;
    return NOSQLITE_OK;
}

/* ---- commands --------------------------------------------------------- */

static void print_help(FILE *out) {
    fputs("Commands:\n"
          "  open <file>                    open or create a database file\n"
          "  collections                    list collections\n"
          "  create <collection>            create a collection\n"
          "  insert <coll> key=value ...    insert a document\n"
          "  get <coll> <uuid>              fetch a document by _id\n"
          "  delete <coll> <uuid>           delete a document by _id\n"
          "  list <coll>                    print all documents\n"
          "  count <coll>                   number of documents\n"
          "  help                           show this help\n"
          "  quit | exit                    leave the shell\n"
          "Values: null, true, false, 42, 1.5, a-uuid, \"quoted text\", text\n",
          out);
}

static int require_db(Cli *cli, FILE *err) {
    if (cli->db == NULL) {
        fputs("error: no database open (use: open <file>)\n", err);
        return 0;
    }
    return 1;
}

static Collection *require_collection(Cli *cli, const char *name, FILE *err) {
    Collection *c = db_get_collection(cli->db, name);
    if (c == NULL) {
        fprintf(err, "error: collection '%s' not found\n", name);
    }
    return c;
}

static void report(FILE *err, const char *what, int rc) {
    fprintf(err, "error: %s: %s\n", what, nosqlite_strerror(rc));
}

static int print_visitor(const uint8_t *doc, size_t len, void *ctx) {
    FILE *out = ctx;
    doc_print(out, doc, len);
    fputc('\n', out);
    return 0;
}

static void cmd_open(Cli *cli, int argc, char **argv, FILE *out, FILE *err) {
    if (argc != 2) {
        fputs("usage: open <file>\n", err);
        return;
    }
    Database *db = NULL;
    int rc = db_open(argv[1], &db);
    if (rc != NOSQLITE_OK) {
        report(err, "cannot open database", rc);
        return;
    }
    db_close(cli->db);
    cli->db = db;
    fprintf(out, "opened %s (%zu collection(s))\n", argv[1], db_collection_count(db));
}

static void cmd_collections(Cli *cli, FILE *out, FILE *err) {
    if (!require_db(cli, err)) {
        return;
    }
    for (size_t i = 0; i < db_collection_count(cli->db); i++) {
        Collection *c = db_collection_at(cli->db, i);
        fprintf(out, "%s (%zu)\n", collection_name(c), collection_count(c));
    }
}

static void cmd_create(Cli *cli, int argc, char **argv, FILE *out, FILE *err) {
    if (!require_db(cli, err)) {
        return;
    }
    if (argc != 2) {
        fputs("usage: create <collection>\n", err);
        return;
    }
    int rc = db_create_collection(cli->db, argv[1], NULL);
    if (rc != NOSQLITE_OK) {
        report(err, "cannot create collection", rc);
        return;
    }
    fprintf(out, "created %s\n", argv[1]);
}

static void cmd_insert(Cli *cli, int argc, char **argv, FILE *out, FILE *err) {
    if (!require_db(cli, err)) {
        return;
    }
    if (argc < 2) {
        fputs("usage: insert <collection> key=value ...\n", err);
        return;
    }
    Collection *c = require_collection(cli, argv[1], err);
    if (c == NULL) {
        return;
    }

    DocBuilder b;
    doc_builder_init(&b);
    for (int i = 2; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (eq == NULL || eq == argv[i]) {
            fprintf(err, "error: expected key=value, got '%s'\n", argv[i]);
            doc_builder_free(&b);
            return;
        }
        *eq = '\0';
        int rc = cli_add_field(&b, argv[i], eq + 1);
        if (rc != NOSQLITE_OK) {
            report(err, argv[i], rc);
            doc_builder_free(&b);
            return;
        }
    }

    uint8_t *doc = NULL;
    size_t len = 0;
    int rc = doc_builder_finish(&b, &doc, &len);
    doc_builder_free(&b);
    if (rc != NOSQLITE_OK) {
        report(err, "cannot build document", rc);
        return;
    }

    Uuid id;
    rc = collection_insert(c, doc, len, &id);
    free(doc);
    if (rc != NOSQLITE_OK) {
        report(err, "insert failed", rc);
        return;
    }
    char text[UUID_STRING_SIZE];
    uuid_to_string(&id, text);
    fprintf(out, "inserted %s\n", text);
}

static void cmd_get_delete(Cli *cli, int is_delete, int argc, char **argv, FILE *out, FILE *err) {
    if (!require_db(cli, err)) {
        return;
    }
    if (argc != 3) {
        fprintf(err, "usage: %s <collection> <uuid>\n", argv[0]);
        return;
    }
    Collection *c = require_collection(cli, argv[1], err);
    if (c == NULL) {
        return;
    }
    Uuid id;
    if (!uuid_parse(argv[2], &id)) {
        fprintf(err, "error: '%s' is not a valid uuid\n", argv[2]);
        return;
    }

    if (is_delete) {
        int rc = collection_delete(c, &id);
        if (rc != NOSQLITE_OK) {
            report(err, "delete failed", rc);
            return;
        }
        fputs("deleted\n", out);
        return;
    }

    uint8_t *doc;
    size_t len;
    int rc = collection_find_by_id(c, &id, &doc, &len);
    if (rc != NOSQLITE_OK) {
        report(err, "get failed", rc);
        return;
    }
    doc_print(out, doc, len);
    fputc('\n', out);
    free(doc);
}

static void cmd_list(Cli *cli, int argc, char **argv, FILE *out, FILE *err) {
    if (!require_db(cli, err)) {
        return;
    }
    if (argc != 2) {
        fputs("usage: list <collection>\n", err);
        return;
    }
    Collection *c = require_collection(cli, argv[1], err);
    if (c == NULL) {
        return;
    }
    int rc = collection_scan(c, print_visitor, out);
    if (rc != NOSQLITE_OK) {
        report(err, "list failed", rc);
    }
}

static void cmd_count(Cli *cli, int argc, char **argv, FILE *out, FILE *err) {
    if (!require_db(cli, err)) {
        return;
    }
    if (argc != 2) {
        fputs("usage: count <collection>\n", err);
        return;
    }
    Collection *c = require_collection(cli, argv[1], err);
    if (c != NULL) {
        fprintf(out, "%zu\n", collection_count(c));
    }
}

void cli_init(Cli *cli) {
    cli->db = NULL;
}

void cli_close(Cli *cli) {
    db_close(cli->db);
    cli->db = NULL;
}

int cli_execute(Cli *cli, const char *line, FILE *out, FILE *err) {
    char buf[MAX_LINE];
    if (strlen(line) >= sizeof(buf)) {
        fputs("error: line too long\n", err);
        return CLI_CONTINUE;
    }
    strcpy(buf, line);

    char *argv[MAX_TOKENS];
    int argc = 0;
    if (tokenize(buf, argv, MAX_TOKENS, &argc) != NOSQLITE_OK) {
        fputs("error: unbalanced quotes or too many arguments\n", err);
        return CLI_CONTINUE;
    }
    if (argc == 0 || argv[0][0] == '#') {
        return CLI_CONTINUE;
    }

    const char *cmd = argv[0];
    if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0) {
        return CLI_QUIT;
    } else if (strcmp(cmd, "help") == 0) {
        print_help(out);
    } else if (strcmp(cmd, "open") == 0) {
        cmd_open(cli, argc, argv, out, err);
    } else if (strcmp(cmd, "collections") == 0) {
        cmd_collections(cli, out, err);
    } else if (strcmp(cmd, "create") == 0) {
        cmd_create(cli, argc, argv, out, err);
    } else if (strcmp(cmd, "insert") == 0) {
        cmd_insert(cli, argc, argv, out, err);
    } else if (strcmp(cmd, "get") == 0) {
        cmd_get_delete(cli, 0, argc, argv, out, err);
    } else if (strcmp(cmd, "delete") == 0) {
        cmd_get_delete(cli, 1, argc, argv, out, err);
    } else if (strcmp(cmd, "list") == 0) {
        cmd_list(cli, argc, argv, out, err);
    } else if (strcmp(cmd, "count") == 0) {
        cmd_count(cli, argc, argv, out, err);
    } else {
        fprintf(err, "error: unknown command '%s' (try: help)\n", cmd);
    }
    return CLI_CONTINUE;
}
