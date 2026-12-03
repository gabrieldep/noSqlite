#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api/env.h"
#include "bson/json.h"
#include "platform/platform.h"

static const char *DIR_NAME = "test_env_data";

static int remove_entry(const char *name, void *ctx)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", (const char *)ctx, name);
    remove(path);
    return 0;
}

static Env *open_fresh(void)
{
    plat_list_dir(DIR_NAME, remove_entry, (void *)DIR_NAME);
    remove(DIR_NAME);
    Env *env = NULL;
    cr_assert_eq(env_open(DIR_NAME, &env), NOSQLITE_OK);
    return env;
}

static void cleanup(Env *env)
{
    env_close(env);
    plat_list_dir(DIR_NAME, remove_entry, (void *)DIR_NAME);
    remove(DIR_NAME);
}

static Env *reopen(Env *env)
{
    env_close(env);
    Env *again = NULL;
    cr_assert_eq(env_open(DIR_NAME, &again), NOSQLITE_OK);
    return again;
}

Test(env, databases_are_opened_lazily_and_listed)
{
    Env *env = open_fresh();
    Database *db = NULL;
    NsError err;
    cr_assert_eq(env_get_db(env, "loja", false, &db, &err), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_not(plat_file_exists("test_env_data/loja.nosqlite"));
    cr_assert_eq(env_get_db(env, "loja", true, &db, NULL), NOSQLITE_OK);
    cr_assert_str_eq(db_name(db), "loja");
    cr_assert(plat_file_exists("test_env_data/loja.nosqlite"));
    Database *same = NULL;
    cr_assert_eq(env_get_db(env, "loja", false, &same, NULL), NOSQLITE_OK);
    cr_assert_eq(same, db, "an open database is reused");
    cr_assert_eq(env_get_db(env, "rh", true, &db, NULL), NOSQLITE_OK);
    cr_assert_eq(env_get_db(env, "admin", true, &db, NULL), NOSQLITE_OK);

    /* Files that are not databases are ignored by the listing. */
    FILE *f = fopen("test_env_data/notes.txt", "w");
    fputs("x", f);
    fclose(f);

    char **names = NULL;
    size_t count = 0;
    cr_assert_eq(env_list_dbs(env, &names, &count), NOSQLITE_OK);
    cr_assert_eq(count, 3);
    cr_assert_str_eq(names[0], "admin");
    cr_assert_str_eq(names[1], "loja");
    cr_assert_str_eq(names[2], "rh");
    env_free_names(names, count);
    cr_assert_gt(env_db_file_size(env, "loja"), 0);
    cleanup(env);
}

Test(env, invalid_database_names_are_rejected)
{
    Env *env = open_fresh();
    const char *invalid[] = {"",    "a/b",  "a\\b", "..",   ".",    "a.b",  "a b", "a$b",  "a*b",  "a<b",
                             "a>b", "a:b",  "a|b",  "a?b",  "a\"b", "con",  "NUL", "LPT1", "com9", "a\tb",
                             "../../etc/passwd"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        Database *db = NULL;
        NsError err;
        ns_error_clear(&err);
        cr_assert_eq(env_get_db(env, invalid[i], true, &db, &err), NOSQLITE_ERR_INVALID_ARGUMENT, "'%s'",
                     invalid[i]);
        cr_assert_eq(err.code, MONGO_INVALID_NAMESPACE, "'%s'", invalid[i]);
        cr_assert_not(env_valid_db_name(invalid[i], NULL));
    }
    char long_name[NOSQLITE_MAX_DB_NAME + 2];
    memset(long_name, 'a', sizeof(long_name));
    long_name[NOSQLITE_MAX_DB_NAME + 1] = '\0';
    cr_assert_not(env_valid_db_name(long_name, NULL));
    long_name[NOSQLITE_MAX_DB_NAME] = '\0';
    cr_assert(env_valid_db_name(long_name, NULL));
    cr_assert(env_valid_db_name("my-db_2", NULL));
    cr_assert(env_valid_db_name("console", NULL), "only exact device names are reserved");

    char **names = NULL;
    size_t count = 0;
    env_list_dbs(env, &names, &count);
    cr_assert_eq(count, 0, "nothing was created");
    env_free_names(names, count);
    cr_assert_not(plat_file_exists("etc/passwd.nosqlite"));
    cleanup(env);
}

Test(env, names_differing_only_by_case_are_refused)
{
    Env *env = open_fresh();
    Database *db = NULL;
    cr_assert_eq(env_get_db(env, "Loja", true, &db, NULL), NOSQLITE_OK);
    NsError err;
    cr_assert_eq(env_get_db(env, "loja", true, &db, &err), NOSQLITE_ERR_ALREADY_EXISTS);
    cr_assert_eq(err.code, MONGO_DATABASE_DIFFER_CASE);
    cr_assert_not_null(strstr(err.msg, "already have: [Loja]"), "%s", err.msg);
    cleanup(env);
}

Test(env, drop_database_deletes_the_file)
{
    Env *env = open_fresh();
    Database *db = NULL;
    cr_assert_eq(env_get_db(env, "temp", true, &db, NULL), NOSQLITE_OK);
    cr_assert_eq(db_create_collection(db, "c", NULL, NULL), NOSQLITE_OK);
    cr_assert_eq(env_drop_db(env, "temp", NULL), NOSQLITE_OK);
    cr_assert_not(plat_file_exists("test_env_data/temp.nosqlite"));
    NsError err;
    cr_assert_eq(env_drop_db(env, "temp", &err), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(env_get_db(env, "temp", false, &db, NULL), NOSQLITE_ERR_NOT_FOUND);
    /* Recreating gives an empty database. */
    cr_assert_eq(env_get_db(env, "temp", true, &db, NULL), NOSQLITE_OK);
    cr_assert_eq(db_collection_count(db), 0);
    cleanup(env);
}

Test(env, five_hundred_collections_persist)
{
    Env *env = open_fresh();
    Database *db = NULL;
    cr_assert_eq(env_get_db(env, "many", true, &db, NULL), NOSQLITE_OK);
    char name[64];
    for (int i = 0; i < 500; i++) {
        snprintf(name, sizeof(name), "collection_with_a_longish_name_%03d", i);
        Collection *c = NULL;
        NsError err;
        cr_assert_eq(db_create_collection(db, name, &c, &err), NOSQLITE_OK, "%d: %s", i, err.msg);
        BsonDoc d = {0};
        char json[64];
        snprintf(json, sizeof(json), "{\"_id\":%d}", i);
        json_to_bson(json, strlen(json), &d, NULL);
        cr_assert_eq(collection_insert(c, d.data, d.len, NULL, NULL), NOSQLITE_OK);
        bson_doc_free(&d);
    }
    for (int i = 0; i < 500; i += 2) {
        snprintf(name, sizeof(name), "collection_with_a_longish_name_%03d", i);
        cr_assert_eq(db_drop_collection(db, name, NULL), NOSQLITE_OK);
    }

    env = reopen(env);
    cr_assert_eq(env_get_db(env, "many", false, &db, NULL), NOSQLITE_OK);
    cr_assert_eq(db_collection_count(db), 250);
    for (int i = 0; i < 500; i++) {
        snprintf(name, sizeof(name), "collection_with_a_longish_name_%03d", i);
        Collection *c = db_get_collection(db, name);
        if (i % 2 == 0) {
            cr_assert_null(c, "%s", name);
        } else {
            cr_assert_not_null(c, "%s", name);
            cr_assert_eq(collection_count(c), 1);
            BsonValue id = bson_int32(i);
            BsonDoc found = {0};
            cr_assert_eq(collection_find_by_id(c, &id, &found), NOSQLITE_OK);
            bson_doc_free(&found);
        }
    }
    cleanup(env);
}

Test(env, lock_and_flush)
{
    Env *env = open_fresh();
    env_lock(env);
    Database *db = NULL;
    cr_assert_eq(env_get_db(env, "x", true, &db, NULL), NOSQLITE_OK);
    cr_assert_eq(env_flush(env), NOSQLITE_OK);
    cr_assert_eq(env_sync(env), NOSQLITE_OK);
    env_unlock(env);
    cr_assert_str_eq(env_dir(env), DIR_NAME);
    cleanup(env);
}
