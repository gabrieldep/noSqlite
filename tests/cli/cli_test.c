#define _POSIX_C_SOURCE 200809L /* open_memstream */

#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli.h"
#include "errors/storage_error.h"

static const char *TEST_DB = "test_cli.db";

typedef struct Run {
    char *out;
    size_t out_len;
    char *err;
    size_t err_len;
} Run;

/* Executes one line and captures stdout/stderr. */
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

static void ok(Cli *cli, const char *line, Run *r)
{
    run(cli, line, r);
    cr_assert_eq(r->err_len, 0, "'%s' failed: %s", line, r->err);
}

static void extract_uuid(const char *text, char out[UUID_STRING_SIZE])
{
    const char *p = strstr(text, "inserted ");
    cr_assert_not_null(p);
    memcpy(out, p + 9, 36);
    out[36] = '\0';
}

static void open_fresh(Cli *cli)
{
    remove(TEST_DB);
    cli_init(cli);
    char line[128];
    snprintf(line, sizeof(line), "open %s", TEST_DB);
    Run r;
    ok(cli, line, &r);
    release(&r);
}

Test(cli, quit_and_exit_stop_the_shell)
{
    Cli cli;
    cli_init(&cli);
    Run r;
    cr_assert_eq(run(&cli, "quit", &r), CLI_QUIT);
    release(&r);
    cr_assert_eq(run(&cli, "  exit  ", &r), CLI_QUIT);
    release(&r);
    cr_assert_eq(run(&cli, "help", &r), CLI_CONTINUE);
    cr_assert_not_null(strstr(r.out, "insert"));
    release(&r);
}

Test(cli, blank_lines_and_comments_are_ignored)
{
    Cli cli;
    cli_init(&cli);
    Run r;
    cr_assert_eq(run(&cli, "", &r), CLI_CONTINUE);
    cr_assert_eq(r.out_len + r.err_len, 0);
    release(&r);
    cr_assert_eq(run(&cli, "# a comment", &r), CLI_CONTINUE);
    cr_assert_eq(r.out_len + r.err_len, 0);
    release(&r);
}

Test(cli, commands_need_an_open_database)
{
    Cli cli;
    cli_init(&cli);
    Run r;
    run(&cli, "create users", &r);
    cr_assert_not_null(strstr(r.err, "no database open"));
    release(&r);
    run(&cli, "bogus", &r);
    cr_assert_not_null(strstr(r.err, "unknown command"));
    release(&r);
}

Test(cli, insert_get_list_count_delete_flow)
{
    Cli cli;
    open_fresh(&cli);
    Run r;

    ok(&cli, "create users", &r);
    release(&r);
    run(&cli, "create users", &r);
    cr_assert_not_null(strstr(r.err, "already exists"));
    release(&r);

    ok(&cli, "insert users name=ana age=30 score=1.5 admin=true nick=null note=\"hello world\"", &r);
    char id[UUID_STRING_SIZE];
    extract_uuid(r.out, id);
    release(&r);

    char line[128];
    snprintf(line, sizeof(line), "get users %s", id);
    ok(&cli, line, &r);
    cr_assert_not_null(strstr(r.out, "\"name\": \"ana\""));
    cr_assert_not_null(strstr(r.out, "\"age\": 30"));
    cr_assert_not_null(strstr(r.out, "\"score\": 1.5"));
    cr_assert_not_null(strstr(r.out, "\"admin\": true"));
    cr_assert_not_null(strstr(r.out, "\"nick\": null"));
    cr_assert_not_null(strstr(r.out, "\"note\": \"hello world\""));
    release(&r);

    ok(&cli, "count users", &r);
    cr_assert_str_eq(r.out, "1\n");
    release(&r);
    ok(&cli, "list users", &r);
    cr_assert_not_null(strstr(r.out, id));
    release(&r);
    ok(&cli, "collections", &r);
    cr_assert_str_eq(r.out, "users (1)\n");
    release(&r);

    snprintf(line, sizeof(line), "delete users %s", id);
    ok(&cli, line, &r);
    release(&r);
    snprintf(line, sizeof(line), "get users %s", id);
    run(&cli, line, &r);
    cr_assert_not_null(strstr(r.err, "not found"));
    release(&r);

    cli_close(&cli);
    remove(TEST_DB);
}

Test(cli, data_survives_reopening_the_database)
{
    Cli cli;
    open_fresh(&cli);
    Run r;
    ok(&cli, "create notes", &r);
    release(&r);
    ok(&cli, "insert notes title=\"first note\"", &r);
    char id[UUID_STRING_SIZE];
    extract_uuid(r.out, id);
    release(&r);
    cli_close(&cli);

    cli_init(&cli);
    ok(&cli, "open test_cli.db", &r);
    cr_assert_not_null(strstr(r.out, "1 collection(s)"));
    release(&r);
    char line[128];
    snprintf(line, sizeof(line), "get notes %s", id);
    ok(&cli, line, &r);
    cr_assert_not_null(strstr(r.out, "first note"));
    release(&r);
    cli_close(&cli);
    remove(TEST_DB);
}

Test(cli, usage_and_argument_errors)
{
    Cli cli;
    open_fresh(&cli);
    Run r;
    ok(&cli, "create c", &r);
    release(&r);

    run(&cli, "insert", &r);
    cr_assert_not_null(strstr(r.err, "usage"));
    release(&r);
    run(&cli, "insert missing a=1", &r);
    cr_assert_not_null(strstr(r.err, "not found"));
    release(&r);
    run(&cli, "insert c noequals", &r);
    cr_assert_not_null(strstr(r.err, "key=value"));
    release(&r);
    run(&cli, "insert c a=\"unterminated", &r);
    cr_assert_not_null(strstr(r.err, "unbalanced"));
    release(&r);
    run(&cli, "get c not-a-uuid", &r);
    cr_assert_not_null(strstr(r.err, "not a valid uuid"));
    release(&r);
    run(&cli, "insert c _id=\"text\"", &r);
    cr_assert_not_null(strstr(r.err, "invalid document"));
    release(&r);
    run(&cli, "open", &r);
    cr_assert_not_null(strstr(r.err, "usage"));
    release(&r);

    cli_close(&cli);
    remove(TEST_DB);
}

Test(cli, add_field_infers_types)
{
    DocBuilder b;
    doc_builder_init(&b);
    cr_assert_eq(cli_add_field(&b, "a", "42"), NOSQLITE_OK);
    cr_assert_eq(cli_add_field(&b, "b", "-7"), NOSQLITE_OK);
    cr_assert_eq(cli_add_field(&b, "c", "3000000000"), NOSQLITE_OK);
    cr_assert_eq(cli_add_field(&b, "d", "2.5"), NOSQLITE_OK);
    cr_assert_eq(cli_add_field(&b, "e", "1e3"), NOSQLITE_OK);
    cr_assert_eq(cli_add_field(&b, "f", "\"123\""), NOSQLITE_OK);
    cr_assert_eq(cli_add_field(&b, "g", "inf"), NOSQLITE_OK);
    cr_assert_eq(cli_add_field(&b, "h", "12abc"), NOSQLITE_OK);
    cr_assert_eq(cli_add_field(&b, "i", "true"), NOSQLITE_OK);
    cr_assert_eq(cli_add_field(&b, "j", "123e4567-e89b-42d3-a456-426614174000"), NOSQLITE_OK);
    cr_assert_eq(cli_add_field(&b, "k", ""), NOSQLITE_OK);
    uint8_t *doc;
    size_t len;
    cr_assert_eq(doc_builder_finish(&b, &doc, &len), NOSQLITE_OK);
    doc_builder_free(&b);

    struct {
        const char *key;
        DocType type;
    } expected[] = {
        {"a", DOC_INT32},  {"b", DOC_INT32},  {"c", DOC_INT64},  {"d", DOC_DOUBLE},
        {"e", DOC_DOUBLE}, {"f", DOC_STRING}, {"g", DOC_STRING}, {"h", DOC_STRING},
        {"i", DOC_BOOL},   {"j", DOC_UUID},   {"k", DOC_STRING},
    };
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
        DocValue v;
        cr_assert_eq(doc_get(doc, len, expected[i].key, &v), NOSQLITE_OK);
        cr_assert_eq(v.type, expected[i].type, "key %s", expected[i].key);
    }
    DocValue v;
    doc_get(doc, len, "c", &v);
    cr_assert_eq(v.as.i64, 3000000000LL);
    doc_get(doc, len, "f", &v);
    cr_assert_str_eq(v.as.str.data, "123");
    free(doc);
}
