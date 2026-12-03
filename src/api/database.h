#ifndef NOSQLITE_DATABASE_H
#define NOSQLITE_DATABASE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../bson/bson.h"
#include "../core/index/secondary_index.h"
#include "../core/storage/heap.h"
#include "../errors/error.h"

/*
 * Client API: one database per file, collections of BSON documents.
 *
 * Every stored document has an "_id" (an ObjectId is generated, and put
 * first, when it is missing). Documents can be up to 16 MB; the ones larger
 * than a page are stored in overflow pages. The catalog is a chain of pages
 * with one BSON record per collection, so there is no fixed limit on the
 * number of collections.
 *
 * Functions return NOSQLITE_OK or a NOSQLITE_ERR_* code. Those taking an
 * NsError also describe the problem there (MongoDB code + message).
 * Nothing here is thread-safe: the server serializes calls with the
 * environment lock (env.h).
 */

typedef struct Database Database;
typedef struct Collection Collection;

#define NOSQLITE_MAX_DOC_SIZE BSON_MAX_DOC_SIZE
#define NOSQLITE_MAX_COLLECTION_NAME 200
#define NOSQLITE_FILE_EXTENSION ".nosqlite"

/* Opens (or creates) a database file. The database name is the file name
 * without directory and extension. */
int db_open(const char *path, Database **out);
/* Same, with an explicit name (used in messages such as "db.coll"). */
int db_open_named(const char *path, const char *name, Database **out);

/* Writes every dirty page and releases all resources. */
void db_close(Database *db);
/* Writes dirty pages to the OS (no fsync). */
int db_flush(Database *db);
/* db_flush + fsync. */
int db_sync(Database *db);

const char *db_name(const Database *db);
const char *db_path(const Database *db);
/* Size of the file including pages not flushed yet (page count x 4096). */
uint64_t db_size_bytes(Database *db);

/* MongoDB rules: 1..200 bytes, no '$' or NUL, not starting with '.' or
 * "system.". */
bool db_valid_collection_name(const char *name);

int db_create_collection(Database *db, const char *name, Collection **out, NsError *err);
int db_drop_collection(Database *db, const char *name, NsError *err);
Collection *db_get_collection(Database *db, const char *name);
size_t db_collection_count(const Database *db);
Collection *db_collection_at(const Database *db, size_t index);

typedef struct DbStats {
    uint64_t collections;
    uint64_t objects;
    uint64_t data_size;    /* sum of document sizes */
    uint64_t storage_size; /* pages used by collections */
    uint64_t file_size;
    uint64_t indexes;
    uint64_t index_size; /* estimate of the in-memory indexes */
} DbStats;

int db_stats(Database *db, DbStats *out);

/* ---- collections ---------------------------------------------------------- */

const char *collection_name(const Collection *c);
Database *collection_db(const Collection *c);
size_t collection_count(const Collection *c);
uint64_t collection_data_size(const Collection *c);
uint64_t collection_storage_size(const Collection *c);
const uint8_t *collection_uuid(const Collection *c); /* 16 bytes */

/* Inserts a document. When out_id is not NULL it receives {_id: <value>}.
 * NOSQLITE_ERR_DUPLICATE_KEY when the _id already exists. */
int collection_insert(Collection *c, const uint8_t *doc, size_t len, BsonDoc *out_id, NsError *err);

int collection_find_by_id(Collection *c, const BsonValue *id, BsonDoc *out);
int collection_delete_by_id(Collection *c, const BsonValue *id);

/* Visits every document in storage order. The pointer is only valid during
 * the call; the visitor must not modify the collection. Return non-zero to
 * stop. */
typedef int (*DocVisitor)(const uint8_t *doc, size_t len, void *ctx);
int collection_scan(Collection *c, DocVisitor visitor, void *ctx);

/* ---- lower level, used by the query layer -------------------------------- */

typedef int (*RecordVisitor)(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx);
int collection_scan_records(Collection *c, RecordVisitor visitor, void *ctx);
int collection_read(Collection *c, RecordLocation loc, BsonDoc *out);
/* Location of the document with this canonical _id key (bson_key_append). */
int collection_locate_key(Collection *c, const uint8_t *key, size_t key_len, RecordLocation *out);
int collection_locate_id(Collection *c, const BsonValue *id, RecordLocation *out);

/* Replaces the document at *loc (which may move). The _id must not change. */
int collection_replace(Collection *c, RecordLocation *loc, const uint8_t *doc, size_t len, NsError *err);
int collection_remove(Collection *c, RecordLocation loc);

/* ---- secondary indexes (the _id index is implicit and always present) ----- */

/* Builds the index from the existing documents and stores its definition in
 * the catalog. An identical existing index is not an error (*created stays
 * false). Unique violations fail with DuplicateKey (11000). */
int collection_create_index(Collection *c, const IndexSpec *spec, bool *created, NsError *err);
/* name "*" drops every secondary index; "_id_" cannot be dropped. */
int collection_drop_index(Collection *c, const char *name, NsError *err);
size_t collection_index_count(const Collection *c);
SecondaryIndex *collection_index_at(const Collection *c, size_t i);
SecondaryIndex *collection_find_index(const Collection *c, const char *name);

#endif /* NOSQLITE_DATABASE_H */
