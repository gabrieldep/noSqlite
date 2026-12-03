#ifndef NOSQLITE_SORT_H
#define NOSQLITE_SORT_H

#include <stddef.h>

#include "../bson/bson.h"
#include "../errors/error.h"

/*
 * Sort specifications ({age: -1, name: 1}). Values compare in BSON order;
 * for arrays MongoDB uses the smallest element when ascending and the
 * largest when descending; missing fields sort as null and empty arrays
 * below null. Sorting is stable: equal keys keep their input order.
 */

typedef struct SortKey {
    char *path;
    size_t len;
    int dir; /* 1 or -1 */
} SortKey;

typedef struct SortSpec {
    SortKey *keys;
    size_t n;
    int natural; /* {$natural: 1|-1}: storage order (or its reverse); 0 otherwise */
} SortSpec;

/* An empty or NULL spec gives n == 0 (no sorting). */
int sort_spec_parse(const uint8_t *spec, size_t len, SortSpec *out, NsError *err);
void sort_spec_free(SortSpec *s);

/* The value a document sorts by for one key (points into the document). */
BsonValue sort_key_value(const SortKey *key, const uint8_t *doc, size_t len);

int sort_compare_docs(const SortSpec *s, const uint8_t *a, size_t alen, const uint8_t *b, size_t blen);

/* Stable sort of documents in place. */
int sort_docs(const SortSpec *s, BsonDoc *docs, size_t n);

#endif /* NOSQLITE_SORT_H */
