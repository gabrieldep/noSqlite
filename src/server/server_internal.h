#ifndef NOSQLITE_SERVER_INTERNAL_H
#define NOSQLITE_SERVER_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>

#include "../api/env.h"
#include "../bson/bson.h"
#include "../errors/error.h"
#include "../platform/net.h"
#include "../platform/platform.h"
#include "../query/aggregate.h"
#include "../query/query.h"
#include "server.h"
#include "wire.h"

#define MAX_LISTENERS 8
#define REPLY_BATCH_BYTES (16u * 1024u * 1024u)

/* ---- cursors ----------------------------------------------------------------- */

typedef enum { CURSOR_FIND, CURSOR_DOCS } CursorKind;

typedef struct ServerCursor {
    int64_t id;
    char db[80];
    char *coll;
    char *ns; /* "db.coll" (or "db.$cmd.listCollections") */
    CursorKind kind;
    FindCursor *find; /* CURSOR_FIND: _id snapshot, documents fetched on demand */
    BsonDoc pending;  /* CURSOR_FIND: a document read but not sent yet */
    DocList docs;     /* CURSOR_DOCS: materialized results */
    size_t pos;
    int64_t last_used_ms;
} ServerCursor;

typedef struct CursorTable {
    ServerCursor **items;
    size_t n, cap;
    size_t max;
    int64_t timeout_ms;
    uint64_t rng;
    uint64_t timed_out; /* for serverStatus */
} CursorTable;

void cursors_init(CursorTable *t, size_t max, int64_t timeout_ms);
void cursors_free(CursorTable *t);
ServerCursor *cursor_new(CursorKind kind, const char *db, const char *coll, const char *ns);
void cursor_free(ServerCursor *c);
/* Registers the cursor (assigning a random non-zero id). On failure the
 * cursor is freed. */
int cursors_add(CursorTable *t, ServerCursor *c, NsError *err);
ServerCursor *cursors_get(CursorTable *t, int64_t id);
void cursors_remove(CursorTable *t, int64_t id);
void cursors_reap(CursorTable *t, int64_t now_ms);
/* Closes every cursor on db (and coll, unless NULL). */
void cursors_drop_ns(CursorTable *t, const char *db, const char *coll);

/* ---- server ---------------------------------------------------------------------- */

typedef struct Counters {
    int64_t insert, query, update, del, getmore, command;
    int64_t bytes_in, bytes_out, requests;
} Counters;

struct Connection {
    Server *srv;
    PlatSocket sock;
    int64_t id;
    char peer[80];
    char local[80];
    Connection *next;
    bool test; /* created by server_test_connection */
};

struct Server {
    ServerConfig cfg; /* the strings point to the copies below */
    char *bind_copy;
    char *data_dir;
    char *capture_dir;
    Env *env; /* NULL once shutting down */
    PlatMutex *mu; /* connections, counters, log */
    CursorTable cursors; /* protected by the environment lock */
    Connection *conns;
    int nconns;
    int64_t total_conns;
    int64_t next_conn_id;
    PlatSocket listeners[MAX_LISTENERS];
    int nlisteners;
    int port;
    volatile int stopping;
    int64_t start_ms;
    int64_t last_reap_ms;
    Counters counters;
    char hostname[256];
    char host_port[300];
    char version[32];
    int64_t start_wall_ms; /* names the capture files */
    int32_t next_request_id;
};

void server_log(Server *srv, const char *fmt, ...) NS_FORMAT_PRINTF(2, 3);

/* ---- commands -------------------------------------------------------------------- */

typedef struct CmdCtx {
    Server *srv;
    Connection *conn;
    const char *db;
    const uint8_t *cmd;
    size_t len;
    const char *name;
    BsonValue arg; /* value of the command's first field */
    BsonBuilder *reply;
    NsError *err;
    bool legacy; /* OP_QUERY */
} CmdCtx;

typedef int (*CmdHandler)(CmdCtx *c);

#define CMD_NO_LOCK 1u    /* does not touch the environment */
#define CMD_ADMIN_ONLY 2u /* must run on the admin database */
#define CMD_WRITE 4u      /* flush dirty pages afterwards */

typedef struct CmdDef {
    const char *name;
    CmdHandler fn;
    unsigned flags;
} CmdDef;

const CmdDef *commands_find(const char *name);

/* Shared helpers for command implementations (commands.c). */
int cmd_error(CmdCtx *c, int code, const char *fmt, ...) NS_FORMAT_PRINTF(3, 4);
bool cmd_get(const CmdCtx *c, const char *field, BsonValue *out);
bool cmd_get_bool(const CmdCtx *c, const char *field, bool def);
/* The collection name in the command's first field. */
int cmd_collection_name(CmdCtx *c, const char **out);
/* Database (NULL with rc == OK when it does not exist and !create). */
int cmd_database(CmdCtx *c, bool create, Database **out);
/* Appends cursor: {firstBatch|nextBatch: [...], id} and leaves the "cursor"
 * document open so the caller can add ns and bson_end() it. batch_size < 0
 * means no document limit (replies still stop near 16 MB), 0 an empty
 * batch. The cursor is registered when documents remain and freed (so its
 * ns must be copied beforehand) when it is exhausted. */
int cmd_cursor_reply(CmdCtx *c, ServerCursor *cur, Collection *coll, int64_t batch_size, bool first_batch,
                     bool single_batch);

/* Data commands (cmd_data.c). */
int cmd_insert(CmdCtx *c);
int cmd_find(CmdCtx *c);
int cmd_get_more(CmdCtx *c);
int cmd_kill_cursors(CmdCtx *c);
int cmd_update(CmdCtx *c);
int cmd_delete(CmdCtx *c);
int cmd_count(CmdCtx *c);
int cmd_distinct(CmdCtx *c);
int cmd_find_and_modify(CmdCtx *c);
int cmd_aggregate(CmdCtx *c);
int cmd_create_indexes(CmdCtx *c);
int cmd_list_indexes(CmdCtx *c);
int cmd_drop_indexes(CmdCtx *c);

#endif /* NOSQLITE_SERVER_INTERNAL_H */
