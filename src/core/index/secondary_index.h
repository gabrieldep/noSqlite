#ifndef NOSQLITE_SECONDARY_INDEX_H
#define NOSQLITE_SECONDARY_INDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../../bson/bson.h"
#include "../../errors/error.h"
#include "../storage/heap.h"

/*
 * Secondary indexes: an ordered in-memory structure (skip list) of
 * (key, record location) entries, rebuilt from the documents when the
 * database opens; only the definition is stored (in the catalog).
 *
 * A key holds one value per indexed field ({a: 1, b: -1} gives [a, b]),
 * compared in BSON order with the field directions, then by location so
 * duplicates are allowed in non-unique indexes. Missing fields index as
 * null. An array value produces one entry per element ("multikey"); two
 * array fields in one compound key are refused (code 171), as in MongoDB.
 */

typedef struct IndexSpec {
    char *name;
    BsonDoc key; /* {field: 1 | -1, ...} */
    bool unique;
    bool sparse;
} IndexSpec;

void index_spec_free(IndexSpec *s);
int index_spec_copy(IndexSpec *dst, const IndexSpec *src);
/* "a_1_b_-1" */
int index_default_name(const uint8_t *key, size_t len, char **out);

/* Keys of one document: each key is a small BSON document {"0": v0, "1": v1}. */
typedef struct KeySet {
    BsonDoc *keys;
    size_t n, cap;
} KeySet;

void keyset_free(KeySet *ks);

typedef struct SecondaryIndex SecondaryIndex;

SecondaryIndex *sindex_create(const IndexSpec *spec);
void sindex_destroy(SecondaryIndex *si);
const IndexSpec *sindex_spec(const SecondaryIndex *si);
size_t sindex_entry_count(const SecondaryIndex *si);
/* True once a document produced more than one key. */
bool sindex_is_multikey(const SecondaryIndex *si);
/* Direction (1 or -1) of field i of the key pattern. */
int sindex_direction(const SecondaryIndex *si, size_t field);
size_t sindex_field_count(const SecondaryIndex *si);
const char *sindex_field(const SecondaryIndex *si, size_t field);

/* Keys a document contributes (none for a sparse index when every field is
 * missing). */
int sindex_doc_keys(const SecondaryIndex *si, const uint8_t *doc, size_t len, KeySet *out, NsError *err);

/* For unique indexes: returns the first key of `keys` already used by a
 * record other than `self` (pass has_self = false for a new document), or
 * NULL when there is no conflict. */
const BsonDoc *sindex_find_duplicate(const SecondaryIndex *si, const KeySet *keys, RecordLocation self,
                                     bool has_self);

int sindex_insert(SecondaryIndex *si, const KeySet *keys, RecordLocation loc);
void sindex_remove(SecondaryIndex *si, const KeySet *keys, RecordLocation loc);

/* Visits, in index order (or reverse), the entries whose first field lies
 * between lo and hi (NULL = unbounded), optionally only values of the same
 * type rank as `bracket` (the type bracketing of MongoDB comparisons).
 * Stops when fn returns non-zero. *keys_examined is incremented per entry. */
typedef int (*IndexVisitor)(RecordLocation loc, void *ctx);

typedef struct IndexRange {
    const BsonValue *lo;
    bool lo_inclusive;
    const BsonValue *hi;
    bool hi_inclusive;
    int bracket_rank; /* -2 = no bracketing */
} IndexRange;

int sindex_scan(const SecondaryIndex *si, const IndexRange *range, bool reverse, IndexVisitor fn, void *ctx,
                uint64_t *keys_examined);

#endif /* NOSQLITE_SECONDARY_INDEX_H */
