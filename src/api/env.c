#include "env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../errors/storage_error.h"
#include "../platform/platform.h"

typedef struct OpenDb {
    char *name;
    Database *db;
} OpenDb;

struct Env {
    char *dir;
    PlatMutex *mu;
    OpenDb *open;
    size_t nopen;
    size_t cap;
    PlatFile *lock; /* <dir>/nosqlite.lock, held while the environment is open */
};

#define ENV_LOCK_FILE "nosqlite.lock"

static char *dup_str(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p != NULL) {
        memcpy(p, s, n);
    }
    return p;
}

static int lower(int c) {
    return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
}

static bool equal_ignore_case(const char *a, const char *b) {
    while (*a && *b) {
        if (lower((unsigned char)*a) != lower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == *b;
}

int env_open(const char *dir, Env **out) {
    if (dir == NULL || dir[0] == '\0' || out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    int rc = plat_mkdir(dir);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    Env *env = calloc(1, sizeof(Env));
    if (env == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    env->dir = dup_str(dir);
    env->mu = plat_mutex_create();
    if (env->dir == NULL || env->mu == NULL) {
        env_close(env);
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    /* Drop a trailing separator so paths are built consistently. */
    size_t n = strlen(env->dir);
    while (n > 1 && (env->dir[n - 1] == '/' || env->dir[n - 1] == '\\')) {
        env->dir[--n] = '\0';
    }
    /* One process per data directory: a server and a CLI (or two servers)
     * sharing it would fight over the database files. */
    char *lock_path = malloc(n + sizeof(ENV_LOCK_FILE) + 2);
    if (lock_path == NULL) {
        env_close(env);
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    snprintf(lock_path, n + sizeof(ENV_LOCK_FILE) + 2, "%s%c%s", env->dir, PLAT_PATH_SEP, ENV_LOCK_FILE);
    rc = plat_file_open(lock_path, &env->lock);
    free(lock_path);
    if (rc != NOSQLITE_OK) {
        env_close(env);
        return rc;
    }
    *out = env;
    return NOSQLITE_OK;
}

void env_close(Env *env) {
    if (env == NULL) {
        return;
    }
    for (size_t i = 0; i < env->nopen; i++) {
        db_close(env->open[i].db);
        free(env->open[i].name);
    }
    free(env->open);
    plat_file_close(env->lock);
    plat_mutex_destroy(env->mu);
    free(env->dir);
    free(env);
}

const char *env_dir(const Env *env) {
    return env == NULL ? NULL : env->dir;
}

void env_lock(Env *env) {
    plat_mutex_lock(env->mu);
}

void env_unlock(Env *env) {
    plat_mutex_unlock(env->mu);
}

static bool reserved_device_name(const char *name) {
    static const char *const names[] = {"con", "prn", "aux", "nul"};
    for (size_t i = 0; i < 4; i++) {
        if (equal_ignore_case(name, names[i])) {
            return true;
        }
    }
    if (strlen(name) == 4 && name[3] >= '1' && name[3] <= '9') {
        char prefix[4] = {(char)lower((unsigned char)name[0]), (char)lower((unsigned char)name[1]),
                          (char)lower((unsigned char)name[2]), '\0'};
        if (strcmp(prefix, "com") == 0 || strcmp(prefix, "lpt") == 0) {
            return true;
        }
    }
    return false;
}

bool env_valid_db_name(const char *name, NsError *err) {
    if (name == NULL || name[0] == '\0') {
        ns_error(err, NOSQLITE_ERR_INVALID_ARGUMENT, MONGO_INVALID_NAMESPACE, "database names cannot be empty");
        return false;
    }
    size_t n = strlen(name);
    if (n > NOSQLITE_MAX_DB_NAME) {
        ns_error(err, NOSQLITE_ERR_INVALID_ARGUMENT, MONGO_INVALID_NAMESPACE,
                 "db name must be at most %d characters, found: %zu", NOSQLITE_MAX_DB_NAME, n);
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || strchr("/\\. \"$*<>:|?", c) != NULL) {
            ns_error(err, NOSQLITE_ERR_INVALID_ARGUMENT, MONGO_INVALID_NAMESPACE,
                     "Invalid database name: '%s' (characters / \\ . \" $ * < > : | ? and spaces are not allowed)",
                     name);
            return false;
        }
    }
    if (reserved_device_name(name)) {
        ns_error(err, NOSQLITE_ERR_INVALID_ARGUMENT, MONGO_INVALID_NAMESPACE,
                 "Invalid database name: '%s' is a reserved device name on Windows", name);
        return false;
    }
    return true;
}

static char *db_file_path(const Env *env, const char *name) {
    size_t dl = strlen(env->dir), nl = strlen(name), el = strlen(NOSQLITE_FILE_EXTENSION);
    char *path = malloc(dl + 1 + nl + el + 1);
    if (path == NULL) {
        return NULL;
    }
    memcpy(path, env->dir, dl);
    path[dl] = PLAT_PATH_SEP;
    memcpy(path + dl + 1, name, nl);
    memcpy(path + dl + 1 + nl, NOSQLITE_FILE_EXTENSION, el + 1);
    return path;
}

/* ---- directory listing ------------------------------------------------------- */

typedef struct NameList {
    char **names;
    size_t count;
    size_t cap;
    int rc;
} NameList;

static int collect_db_file(const char *file, void *ctx) {
    NameList *list = ctx;
    size_t n = strlen(file), el = strlen(NOSQLITE_FILE_EXTENSION);
    if (n <= el || strcmp(file + n - el, NOSQLITE_FILE_EXTENSION) != 0) {
        return 0;
    }
    char *name = malloc(n - el + 1);
    if (name == NULL) {
        list->rc = NOSQLITE_ERR_OUT_OF_MEMORY;
        return 1;
    }
    memcpy(name, file, n - el);
    name[n - el] = '\0';
    if (!env_valid_db_name(name, NULL)) {
        free(name);
        return 0;
    }
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 16;
        char **grown = realloc(list->names, cap * sizeof(char *));
        if (grown == NULL) {
            free(name);
            list->rc = NOSQLITE_ERR_OUT_OF_MEMORY;
            return 1;
        }
        list->names = grown;
        list->cap = cap;
    }
    list->names[list->count++] = name;
    return 0;
}

static int cmp_names(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int env_list_dbs(Env *env, char ***out_names, size_t *out_count) {
    if (env == NULL || out_names == NULL || out_count == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    NameList list = {0};
    int rc = plat_list_dir(env->dir, collect_db_file, &list);
    if (rc == NOSQLITE_OK) {
        rc = list.rc;
    }
    if (rc != NOSQLITE_OK) {
        env_free_names(list.names, list.count);
        return rc;
    }
    if (list.count > 1) {
        qsort(list.names, list.count, sizeof(char *), cmp_names);
    }
    *out_names = list.names;
    *out_count = list.count;
    return NOSQLITE_OK;
}

void env_free_names(char **names, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(names[i]);
    }
    free(names);
}

/* ---- databases ------------------------------------------------------------------ */

static OpenDb *find_open(Env *env, const char *name) {
    for (size_t i = 0; i < env->nopen; i++) {
        if (strcmp(env->open[i].name, name) == 0) {
            return &env->open[i];
        }
    }
    return NULL;
}

int env_get_db(Env *env, const char *name, bool create, Database **out, NsError *err) {
    if (env == NULL || out == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    if (!env_valid_db_name(name, err)) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    OpenDb *o = find_open(env, name);
    if (o != NULL) {
        *out = o->db;
        return NOSQLITE_OK;
    }

    /* Compare against the real directory entries: on case-insensitive file
     * systems "Loja" and "loja" would silently be the same file. */
    char **names = NULL;
    size_t count = 0;
    int rc = env_list_dbs(env, &names, &count);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(err, rc);
    }
    bool exists = false;
    const char *other_case = NULL;
    for (size_t i = 0; i < count; i++) {
        if (strcmp(names[i], name) == 0) {
            exists = true;
        } else if (other_case == NULL && equal_ignore_case(names[i], name)) {
            other_case = names[i];
        }
    }
    if (!exists && other_case != NULL) {
        rc = ns_error(err, NOSQLITE_ERR_ALREADY_EXISTS, MONGO_DATABASE_DIFFER_CASE,
                      "db already exists with different case already have: [%s] trying to create [%s]", other_case,
                      name);
        env_free_names(names, count);
        return rc;
    }
    env_free_names(names, count);
    if (!exists && !create) {
        return ns_error(err, NOSQLITE_ERR_NOT_FOUND, MONGO_NAMESPACE_NOT_FOUND, "database %s not found", name);
    }

    if (env->nopen == env->cap) {
        size_t cap = env->cap ? env->cap * 2 : 8;
        OpenDb *grown = realloc(env->open, cap * sizeof(OpenDb));
        if (grown == NULL) {
            return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        }
        env->open = grown;
        env->cap = cap;
    }
    char *path = db_file_path(env, name);
    char *copy = dup_str(name);
    if (path == NULL || copy == NULL) {
        free(path);
        free(copy);
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    Database *db = NULL;
    rc = db_open_named(path, name, &db);
    free(path);
    if (rc != NOSQLITE_OK) {
        free(copy);
        return ns_error(err, rc, rc == NOSQLITE_ERR_LOCKED ? MONGO_ILLEGAL_OPERATION : MONGO_INTERNAL_ERROR,
                        "cannot open database %s: %s", name, nosqlite_strerror(rc));
    }
    env->open[env->nopen].name = copy;
    env->open[env->nopen].db = db;
    env->nopen++;
    *out = db;
    return NOSQLITE_OK;
}

int env_drop_db(Env *env, const char *name, NsError *err) {
    if (env == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    if (!env_valid_db_name(name, err)) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < env->nopen; i++) {
        if (strcmp(env->open[i].name, name) == 0) {
            db_close(env->open[i].db);
            free(env->open[i].name);
            env->open[i] = env->open[env->nopen - 1];
            env->nopen--;
            break;
        }
    }
    char **names = NULL;
    size_t count = 0;
    int rc = env_list_dbs(env, &names, &count);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(err, rc);
    }
    bool exists = false;
    for (size_t i = 0; i < count; i++) {
        exists = exists || strcmp(names[i], name) == 0;
    }
    env_free_names(names, count);
    if (!exists) {
        return ns_error(err, NOSQLITE_ERR_NOT_FOUND, MONGO_NAMESPACE_NOT_FOUND, "database %s not found", name);
    }
    char *path = db_file_path(env, name);
    if (path == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    rc = plat_remove_file(path);
    free(path);
    return rc == NOSQLITE_OK ? NOSQLITE_OK : ns_error_from_rc(err, rc);
}

uint64_t env_db_file_size(Env *env, const char *name) {
    uint64_t size = 0;
    OpenDb *o = env != NULL && name != NULL ? find_open(env, name) : NULL;
    if (o != NULL) {
        return db_size_bytes(o->db);
    }
    char *path = env != NULL && name != NULL ? db_file_path(env, name) : NULL;
    if (path != NULL) {
        plat_path_size(path, &size);
        free(path);
    }
    return size;
}

int env_flush(Env *env) {
    int first_error = NOSQLITE_OK;
    for (size_t i = 0; env != NULL && i < env->nopen; i++) {
        int rc = db_flush(env->open[i].db);
        if (rc != NOSQLITE_OK && first_error == NOSQLITE_OK) {
            first_error = rc;
        }
    }
    return first_error;
}

int env_sync(Env *env) {
    int first_error = NOSQLITE_OK;
    for (size_t i = 0; env != NULL && i < env->nopen; i++) {
        int rc = db_sync(env->open[i].db);
        if (rc != NOSQLITE_OK && first_error == NOSQLITE_OK) {
            first_error = rc;
        }
    }
    return first_error;
}
