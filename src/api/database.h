#ifndef NOSQLITE_DATABASE_H
#define NOSQLITE_DATABASE_H

#include <stddef.h>
#include <stdint.h>

#include "../core/document/document.h"
#include "../core/document/uuid.h"

/*
 * Client API (Layer 5): databases, collections and documents.
 *
 * Documents are binary buffers in the format described in document.h. Every
 * stored document has an "_id" UUID field (generated on insert when missing).
 * A document must fit in a single page (see NOSQLITE_MAX_DOC_SIZE).
 */

typedef struct Database Database;
typedef struct Collection Collection;

#define NOSQLITE_MAX_COLLECTION_NAME 31
#define NOSQLITE_MAX_DOC_SIZE 4080 /* page size - page header - one slot */

/* Called for each document during a scan. The pointer is only valid during
 * the call. Return non-zero to stop the scan. */
typedef int (*DocVisitor)(const uint8_t *doc, size_t len, void *ctx);

/* Opens (or creates) a database file. */
int db_open(const char *path, Database **out);

/* Flushes everything to disk and releases all resources. */
void db_close(Database *db);

/* Collection names: 1..31 chars of [A-Za-z0-9_-]. */
int db_create_collection(Database *db, const char *name, Collection **out);
Collection *db_get_collection(Database *db, const char *name);
size_t db_collection_count(const Database *db);
Collection *db_collection_at(const Database *db, size_t index);

const char *collection_name(const Collection *c);
size_t collection_count(const Collection *c);

/* Inserts a document. If it has no "_id" a UUID is generated. The final id is
 * returned in out_id (may be NULL). NOSQLITE_ERR_ALREADY_EXISTS on duplicate. */
int collection_insert(Collection *c, const uint8_t *doc, size_t len, Uuid *out_id);

/* Returns a malloc'd copy of the document; the caller must free() it. */
int collection_find_by_id(Collection *c, const Uuid *id, uint8_t **out_doc, size_t *out_len);

int collection_delete(Collection *c, const Uuid *id);

/* Visits every document in storage order. */
int collection_scan(Collection *c, DocVisitor visitor, void *ctx);

#endif /* NOSQLITE_DATABASE_H */
