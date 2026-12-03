#ifndef NOSQLITE_ENV_H
#define NOSQLITE_ENV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../errors/error.h"
#include "database.h"

/*
 * Environment: a data directory holding one <name>.nosqlite file per
 * database. Databases are opened lazily on first use and stay open until
 * they are dropped or the environment is closed.
 *
 * Database names follow MongoDB's portable rules: 1..63 characters, none of
 * / \ . " $ * < > : | ? or space, no control characters, not a reserved
 * Windows device name (CON, NUL, COM1, ...), and not differing only by case
 * from an existing database (code 13297). This keeps every path inside the
 * data directory and behaves the same on case-insensitive file systems.
 *
 * The environment is not thread-safe by itself: callers that share it take
 * env_lock()/env_unlock() around each operation (the server does it once
 * per command).
 */

typedef struct Env Env;

#define NOSQLITE_MAX_DB_NAME 63

/* Opens a data directory, creating it (one level) when missing. The
 * directory stays locked (file nosqlite.lock) until env_close: opening it
 * again, from this or another process, fails with NOSQLITE_ERR_LOCKED. */
int env_open(const char *dir, Env **out);
/* Closes every open database (flushing it) and frees the environment. */
void env_close(Env *env);

const char *env_dir(const Env *env);

bool env_valid_db_name(const char *name, NsError *err);

/* Returns an open database. When the file does not exist: creates it if
 * `create`, otherwise NOSQLITE_ERR_NOT_FOUND. */
int env_get_db(Env *env, const char *name, bool create, Database **out, NsError *err);

/* Database names found in the directory, sorted. Free with env_free_names. */
int env_list_dbs(Env *env, char ***out_names, size_t *out_count);
void env_free_names(char **names, size_t count);

/* Closes the database (if open) and deletes its file.
 * NOSQLITE_ERR_NOT_FOUND when there is no such database. */
int env_drop_db(Env *env, const char *name, NsError *err);

/* Size of <name>.nosqlite on disk (0 when missing). */
uint64_t env_db_file_size(Env *env, const char *name);

/* Flush (or flush + fsync) every open database. */
int env_flush(Env *env);
int env_sync(Env *env);

/* Global mutex: one command at a time inside the engine. */
void env_lock(Env *env);
void env_unlock(Env *env);

#endif /* NOSQLITE_ENV_H */
