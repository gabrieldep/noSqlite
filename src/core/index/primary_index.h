#ifndef NOSQLITE_PRIMARY_INDEX_H
#define NOSQLITE_PRIMARY_INDEX_H

#include <stddef.h>
#include <stdint.h>

#include "../document/uuid.h"

/* In-memory hash index: document UUID -> location (page + slot).
 * Separate chaining; grows when the load factor exceeds 0.75. */

typedef struct RecordLocation {
    uint32_t page_id;
    uint16_t slot;
} RecordLocation;

typedef struct PrimaryIndex PrimaryIndex;

PrimaryIndex *primary_index_create(void);
void primary_index_destroy(PrimaryIndex *idx);

/* Inserts or overwrites. Returns NOSQLITE_OK or NOSQLITE_ERR_OUT_OF_MEMORY. */
int primary_index_put(PrimaryIndex *idx, const Uuid *id, RecordLocation loc);

/* Returns NOSQLITE_OK or NOSQLITE_ERR_NOT_FOUND. */
int primary_index_get(const PrimaryIndex *idx, const Uuid *id, RecordLocation *out);

/* Returns NOSQLITE_OK or NOSQLITE_ERR_NOT_FOUND. */
int primary_index_remove(PrimaryIndex *idx, const Uuid *id);

size_t primary_index_count(const PrimaryIndex *idx);
void primary_index_clear(PrimaryIndex *idx);

#endif /* NOSQLITE_PRIMARY_INDEX_H */
