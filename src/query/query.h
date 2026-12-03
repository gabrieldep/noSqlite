#ifndef NOSQLITE_QUERY_H
#define NOSQLITE_QUERY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../api/database.h"
#include "../bson/bson.h"
#include "../errors/error.h"

/*
 * Query API on top of collections: find (filter, sort, projection, skip,
 * limit) returning an iterator, plus update, delete, count, distinct and
 * findAndModify. Filters, sorts and projections follow MongoDB (see
 * matcher.h, sort.h, projection.h, update.h).
 */

typedef struct FindOptions {
    const uint8_t *filter; /* NULL = {} */
    size_t filter_len;
    const uint8_t *sort;
    size_t sort_len;
    const uint8_t *projection;
    size_t projection_len;
    int64_t skip;
    int64_t limit; /* 0 = no limit; a negative value means its absolute value */
    const uint8_t *hint; /* index name (string doc {"$hint": "name"}) or key pattern; may be NULL */
    size_t hint_len;
} FindOptions;

typedef struct FindStats {
    uint64_t docs_examined;
    uint64_t keys_examined;
    char index_used[128]; /* "" for a collection scan */
} FindStats;

/* The result of a find: the _id of every matching document, in order. The
 * documents are fetched (and projected) one by one by find_cursor_next, so a
 * cursor can outlive the command that created it; documents deleted in the
 * meantime are skipped. */
typedef struct FindCursor FindCursor;

int collection_find(Collection *c, const FindOptions *opts, FindCursor **out, NsError *err);

/* Returns 1 and fills *out (caller frees) for the next document, 0 at the
 * end, or a negated NOSQLITE_ERR_* code. `c` is the collection the cursor
 * was created on (looked up again by callers that keep cursors around). */
int find_cursor_next(FindCursor *cur, Collection *c, BsonDoc *out, NsError *err);
size_t find_cursor_remaining(const FindCursor *cur);
const FindStats *find_cursor_stats(const FindCursor *cur);
void find_cursor_close(FindCursor *cur);

/* Visits every document matching `filter` (an index is used when it helps).
 * The document pointer is only valid during the call and the visitor must
 * not modify the collection; return non-zero to stop. */
int collection_for_each(Collection *c, const uint8_t *filter, size_t filter_len, RecordVisitor visit, void *ctx,
                        FindStats *stats, NsError *err);

/* Number of matching documents (count command / countDocuments). */
int collection_count_matching(Collection *c, const uint8_t *filter, size_t filter_len, int64_t skip, int64_t limit,
                              int64_t *out, NsError *err);

/* Distinct values of `key` (dotted path) among matching documents, as a BSON
 * array document. Arrays contribute their elements. */
int collection_distinct(Collection *c, const char *key, const uint8_t *filter, size_t filter_len, BsonDoc *out,
                        NsError *err);

/* ---- writes -------------------------------------------------------------------- */

typedef struct UpdateResult {
    int64_t matched;
    int64_t modified;
    bool upserted;
    BsonDoc upserted_id; /* {_id: value} when upserted */
} UpdateResult;

/* update = operator document ({$set: ...}) or replacement document. */
int collection_update(Collection *c, const uint8_t *filter, size_t filter_len, const uint8_t *update,
                      size_t update_len, bool multi, bool upsert, UpdateResult *out, NsError *err);
void update_result_free(UpdateResult *r);

/* limit 0 = every match, 1 = only the first one. */
int collection_delete(Collection *c, const uint8_t *filter, size_t filter_len, int64_t limit, int64_t *deleted,
                      NsError *err);

typedef struct FindAndModifyOptions {
    const uint8_t *query;
    size_t query_len;
    const uint8_t *sort;
    size_t sort_len;
    const uint8_t *update; /* NULL with remove = true */
    size_t update_len;
    const uint8_t *fields; /* projection of the returned document */
    size_t fields_len;
    bool remove;
    bool return_new;
    bool upsert;
} FindAndModifyOptions;

typedef struct FindAndModifyResult {
    int64_t n;
    bool updated_existing;
    bool upserted;
    BsonDoc upserted_id; /* {_id: value} */
    BsonDoc value;       /* data == NULL when no document */
} FindAndModifyResult;

int collection_find_and_modify(Collection *c, const FindAndModifyOptions *opts, FindAndModifyResult *out,
                               NsError *err);
void find_and_modify_result_free(FindAndModifyResult *r);

#endif /* NOSQLITE_QUERY_H */
