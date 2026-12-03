#define _POSIX_C_SOURCE 200809L /* open_memstream */

#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli.h"
#include "errors/storage_error.h"
#include "platform/platform.h"

static const char *DATA_DIR = "test_cli_data";

typedef struct Run {
    char *out;
    size_t out_len;
    char *err;
    size_t err_len;
} Run;

static int run(Cli *cli, const char *line, Run *r)
{
    FILE *out = open_memstream(&r->out, &r->out_len);
    FILE *err = open_memstream(&r->err, &r->err_len);
    cr_assert_not_null(out);
    cr_assert_not_null(err);
    int rc = cli_execute(cli, line, out, err);
    fclose(out);
    fclose(err);
    return rc;
}

static void release(Run *r)
{
    free(r->out);
    free(r->err);
}

/* Runs a line that must succeed and returns its output (caller frees). */
static char *ok(Cli *cli, const char *line)
{
    Run r;
    run(cli, line, &r);
    cr_assert_eq(r.err_len, 0, "'%s' failed: %s", line, r.err);
    free(r.err);
    return r.out;
}

/* Runs a line that must fail with a message containing `fragment`. */
static void fails(Cli *cli, const char *line, const char *fragment)
{
    Run r;
    run(cli, line, &r);
    cr_assert_not_null(strstr(r.err, fragment), "'%s': expected '%s' in: %s", line, fragment, r.err);
    release(&r);
}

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

static void open_fresh(Cli *cli)
{
    clean_dir();
    cli_init(cli);
    cr_assert_eq(cli_open_dir(cli, DATA_DIR, stderr), NOSQLITE_OK);
}

Test(cli, quit_exit_help_and_comments)
{
    Cli cli;
    cli_init(&cli);
    Run r;
    cr_assert_eq(run(&cli, "quit", &r), CLI_QUIT);
    release(&r);
    cr_assert_eq(run(&cli, "  exit  ", &r), CLI_QUIT);
    release(&r);
    cr_assert_eq(run(&cli, "help", &r), CLI_CONTINUE);
    cr_assert_not_null(strstr(r.out, "insert <coll> <json>"));
    release(&r);
    cr_assert_eq(run(&cli, "", &r), CLI_CONTINUE);
    cr_assert_eq(r.out_len + r.err_len, 0);
    release(&r);
    cr_assert_eq(run(&cli, "# a comment", &r), CLI_CONTINUE);
    cr_assert_eq(r.out_len + r.err_len, 0);
    release(&r);
}

Test(cli, insert_and_get_documents_with_arrays_and_subdocuments)
{
    Cli cli;
    open_fresh(&cli);
    free(ok(&cli, "use loja"));
    char *out = ok(&cli, "insert users {\"_id\": 1, \"nome\": \"ana\", \"tags\": [\"a\", \"b\"], "
                         "\"dono\": {\"nome\": \"bia\", \"idade\": 40}}");
    cr_assert_str_eq(out, "inserted 1\n");
    free(out);
    out = ok(&cli, "insert users {\"nome\": \"bob\"}");
    cr_assert_not_null(strstr(out, "inserted { \"$oid\": \""), "%s", out);
    free(out);
    out = ok(&cli, "insert users [{\"_id\": 2}, {\"_id\": 3}]");
    cr_assert_str_eq(out, "inserted 2\ninserted 3\n");
    free(out);

    out = ok(&cli, "get users 1");
    cr_assert_str_eq(out, "{ \"_id\": 1, \"nome\": \"ana\", \"tags\": [\"a\", \"b\"], "
                          "\"dono\": { \"nome\": \"bia\", \"idade\": 40 } }\n");
    free(out);
    out = ok(&cli, "count users");
    cr_assert_str_eq(out, "4\n");
    free(out);
    fails(&cli, "insert users {\"_id\": 1}", "E11000 duplicate key");
    cli_close(&cli);

    /* Everything is still there after reopening. */
    cli_init(&cli);
    cr_assert_eq(cli_open_dir(&cli, DATA_DIR, stderr), NOSQLITE_OK);
    free(ok(&cli, "use loja"));
    out = ok(&cli, "get users 1");
    cr_assert_not_null(strstr(out, "\"tags\": [\"a\", \"b\"]"));
    free(out);
    out = ok(&cli, "list users");
    cr_assert_not_null(strstr(out, "\"_id\": 3"));
    free(out);
    free(ok(&cli, "remove users 1"));
    fails(&cli, "get users 1", "not found");
    cli_close(&cli);
    clean_dir();
}

Test(cli, databases_and_collections)
{
    Cli cli;
    open_fresh(&cli);
    char *out = ok(&cli, "db");
    cr_assert_str_eq(out, "test\n");
    free(out);
    free(ok(&cli, "use loja"));
    free(ok(&cli, "create produtos"));
    free(ok(&cli, "insert vendas {\"total\": 10}"));
    free(ok(&cli, "use rh"));
    free(ok(&cli, "insert pessoas {\"nome\": \"ana\"}"));

    out = ok(&cli, "show dbs");
    cr_assert_not_null(strstr(out, "loja"));
    cr_assert_not_null(strstr(out, "rh"));
    free(out);
    free(ok(&cli, "use loja"));
    out = ok(&cli, "show collections");
    cr_assert_str_eq(out, "produtos (0)\nvendas (1)\n");
    free(out);
    free(ok(&cli, "drop produtos"));
    out = ok(&cli, "show collections");
    cr_assert_str_eq(out, "vendas (1)\n");
    free(out);
    fails(&cli, "drop produtos", "ns not found");

    free(ok(&cli, "dropdb rh"));
    out = ok(&cli, "show dbs");
    cr_assert_null(strstr(out, "rh"));
    free(out);
    fails(&cli, "dropdb rh", "not found");
    cli_close(&cli);
    clean_dir();
}

Test(cli, usage_and_argument_errors)
{
    Cli cli;
    open_fresh(&cli);
    fails(&cli, "bogus", "unknown command");
    fails(&cli, "insert", "usage: insert <coll> <json>");
    fails(&cli, "insert c {\"a\": }", "invalid JSON at line 1, column 7");
    fails(&cli, "insert c {\"a\": 1", "unbalanced");
    fails(&cli, "insert c {\"a\":1}x", "expected a space");
    fails(&cli, "use a/b", "Invalid database name");
    fails(&cli, "use ..", "Invalid database name");
    fails(&cli, "use CON", "reserved device name");
    fails(&cli, "get missing 1", "does not exist yet");
    free(ok(&cli, "create c"));
    fails(&cli, "get nope 1", "collection 'nope' not found");
    fails(&cli, "insert c {\"_id\": [1]}", "cannot be of type array");
    fails(&cli, "create $bad", "Invalid collection name");
    fails(&cli, "show stuff", "show what?");
    cli_close(&cli);
    clean_dir();
}

Test(cli, query_commands)
{
    Cli cli;
    open_fresh(&cli);
    free(ok(&cli, "use loja"));
    free(ok(&cli, "insert users [{\"_id\": 1, \"nome\": \"ana\", \"idade\": 30}, {\"_id\": 2, \"nome\": \"bob\", "
                  "\"idade\": 22}, {\"_id\": 3, \"nome\": \"andre\", \"idade\": 41}]"));

    /* Task 7 demo */
    char *out = ok(&cli, "find users {\"idade\": {\"$gt\": 25}}");
    cr_assert_str_eq(out, "{ \"_id\": 1, \"nome\": \"ana\", \"idade\": 30 }\n"
                          "{ \"_id\": 3, \"nome\": \"andre\", \"idade\": 41 }\n");
    free(out);
    /* Task 8 demo */
    out = ok(&cli, "find users {} sort {\"idade\": -1} project {\"nome\": 1}");
    cr_assert_str_eq(out, "{ \"_id\": 3, \"nome\": \"andre\" }\n{ \"_id\": 1, \"nome\": \"ana\" }\n"
                          "{ \"_id\": 2, \"nome\": \"bob\" }\n");
    free(out);
    out = ok(&cli, "find users sort {\"nome\": 1} skip 1 limit 1");
    cr_assert_str_eq(out, "{ \"_id\": 3, \"nome\": \"andre\", \"idade\": 41 }\n");
    free(out);
    /* Task 12 demo */
    out = ok(&cli, "find users {\"nome\": {\"$regex\": \"^an\"}} project {\"_id\": 1}");
    cr_assert_str_eq(out, "{ \"_id\": 1 }\n{ \"_id\": 3 }\n");
    free(out);
    /* Task 9 demo */
    out = ok(&cli, "update users {\"nome\": \"ana\"} {\"$inc\": {\"idade\": 1}}");
    cr_assert_str_eq(out, "matched 1, modified 1\n");
    free(out);
    out = ok(&cli, "find users {\"nome\": \"ana\"}");
    cr_assert_str_eq(out, "{ \"_id\": 1, \"nome\": \"ana\", \"idade\": 31 }\n");
    free(out);
    out = ok(&cli, "update users {\"_id\": 9} {\"$set\": {\"nome\": \"zoe\"}} upsert");
    cr_assert_str_eq(out, "matched 0, modified 0, upserted 9\n");
    free(out);
    out = ok(&cli, "count users {\"idade\": {\"$exists\": true}}");
    cr_assert_str_eq(out, "3\n");
    free(out);
    out = ok(&cli, "distinct users nome {\"idade\": {\"$lt\": 40}}");
    cr_assert_str_eq(out, "[\"ana\", \"bob\"]\n");
    free(out);
    out = ok(&cli, "delete users {\"_id\": 9}");
    cr_assert_str_eq(out, "deleted 1\n");
    free(out);

    /* Task 10: an index changes how many documents are examined */
    out = ok(&cli, "find users {\"nome\": \"bob\"} explain");
    cr_assert_not_null(strstr(out, "3 documents examined"), "%s", out);
    cr_assert_not_null(strstr(out, "collection scan"), "%s", out);
    free(out);
    out = ok(&cli, "createIndex users {\"nome\": 1} unique");
    cr_assert_str_eq(out, "created index nome_1\n");
    free(out);
    out = ok(&cli, "find users {\"nome\": \"bob\"} explain");
    cr_assert_not_null(strstr(out, "1 documents examined, 1 keys examined, nome_1"), "%s", out);
    free(out);
    fails(&cli, "insert users {\"nome\": \"bob\"}", "E11000 duplicate key error collection: loja.users index: nome_1");
    out = ok(&cli, "indexes users");
    cr_assert_str_eq(out, "_id_ { \"_id\": 1 } unique\nnome_1 { \"nome\": 1 } unique\n");
    free(out);
    free(ok(&cli, "dropIndex users nome_1"));

    /* Task 11 demo: sales grouped by category */
    free(ok(&cli, "insert vendas [{\"cat\": \"livro\", \"total\": 10}, {\"cat\": \"jogo\", \"total\": 40}, "
                  "{\"cat\": \"livro\", \"total\": 15}]"));
    out = ok(&cli, "aggregate vendas [{\"$group\": {\"_id\": \"$cat\", \"total\": {\"$sum\": \"$total\"}}}, "
                   "{\"$sort\": {\"total\": -1}}]");
    cr_assert_str_eq(out, "{ \"_id\": \"jogo\", \"total\": 40 }\n{ \"_id\": \"livro\", \"total\": 25 }\n");
    free(out);
    fails(&cli, "aggregate vendas {\"$match\": {}}", "must be a JSON array");
    fails(&cli, "find users {\"a\": {\"$foo\": 1}}", "unknown operator: $foo");
    fails(&cli, "find users bogus 1", "unknown find option");
    cli_close(&cli);
    clean_dir();
}

Test(cli, single_file_mode_locks_the_database)
{
    clean_dir();
    plat_mkdir(DATA_DIR);
    Cli a, b;
    cli_init(&a);
    cli_init(&b);
    cr_assert_eq(cli_open_file(&a, "test_cli_data/loja.nosqlite", stderr), NOSQLITE_OK);
    char *out = ok(&a, "db");
    cr_assert_str_eq(out, "loja\n");
    free(out);

    char *errtext = NULL;
    size_t errlen = 0;
    FILE *err = open_memstream(&errtext, &errlen);
    cr_assert_eq(cli_open_file(&b, "test_cli_data/loja.nosqlite", err), NOSQLITE_ERR_LOCKED);
    fclose(err);
    /* the whole data directory is locked, not only the file */
    cr_assert_not_null(strstr(errtext, "is in use by another process"), "%s", errtext);
    free(errtext);

    err = open_memstream(&errtext, &errlen);
    cr_assert_eq(cli_open_file(&b, "test_cli_data/loja.db", err), NOSQLITE_ERR_INVALID_ARGUMENT);
    fclose(err);
    cr_assert_not_null(strstr(errtext, "must end with .nosqlite"));
    free(errtext);
    cli_close(&a);
    cli_close(&b);
    clean_dir();
}
