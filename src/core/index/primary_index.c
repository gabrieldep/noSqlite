#include "primary_index.h"

#include <stdlib.h>
#include <string.h>

#include "../../errors/storage_error.h"

#define INITIAL_BUCKETS 64

typedef struct Entry {
    Uuid id;
    RecordLocation loc;
    struct Entry *next;
} Entry;

struct PrimaryIndex {
    Entry **buckets;
    size_t bucket_count;
    size_t count;
};

static size_t hash_uuid(const Uuid *id) {
    uint64_t h = 1469598103934665603ULL; /* FNV-1a */
    for (int i = 0; i < UUID_SIZE; i++) {
        h ^= id->bytes[i];
        h *= 1099511628211ULL;
    }
    return (size_t)h;
}

PrimaryIndex *primary_index_create(void) {
    PrimaryIndex *idx = calloc(1, sizeof(PrimaryIndex));
    if (idx == NULL) {
        return NULL;
    }
    idx->buckets = calloc(INITIAL_BUCKETS, sizeof(Entry *));
    if (idx->buckets == NULL) {
        free(idx);
        return NULL;
    }
    idx->bucket_count = INITIAL_BUCKETS;
    return idx;
}

void primary_index_clear(PrimaryIndex *idx) {
    if (idx == NULL) {
        return;
    }
    for (size_t i = 0; i < idx->bucket_count; i++) {
        Entry *e = idx->buckets[i];
        while (e != NULL) {
            Entry *next = e->next;
            free(e);
            e = next;
        }
        idx->buckets[i] = NULL;
    }
    idx->count = 0;
}

void primary_index_destroy(PrimaryIndex *idx) {
    if (idx == NULL) {
        return;
    }
    primary_index_clear(idx);
    free(idx->buckets);
    free(idx);
}

static int grow(PrimaryIndex *idx) {
    size_t new_count = idx->bucket_count * 2;
    Entry **buckets = calloc(new_count, sizeof(Entry *));
    if (buckets == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    for (size_t i = 0; i < idx->bucket_count; i++) {
        Entry *e = idx->buckets[i];
        while (e != NULL) {
            Entry *next = e->next;
            size_t b = hash_uuid(&e->id) % new_count;
            e->next = buckets[b];
            buckets[b] = e;
            e = next;
        }
    }
    free(idx->buckets);
    idx->buckets = buckets;
    idx->bucket_count = new_count;
    return NOSQLITE_OK;
}

int primary_index_put(PrimaryIndex *idx, const Uuid *id, RecordLocation loc) {
    if (idx == NULL || id == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    size_t b = hash_uuid(id) % idx->bucket_count;
    for (Entry *e = idx->buckets[b]; e != NULL; e = e->next) {
        if (uuid_equals(&e->id, id)) {
            e->loc = loc;
            return NOSQLITE_OK;
        }
    }

    if ((idx->count + 1) * 4 > idx->bucket_count * 3) {
        int rc = grow(idx);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
        b = hash_uuid(id) % idx->bucket_count;
    }

    Entry *e = malloc(sizeof(Entry));
    if (e == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    e->id = *id;
    e->loc = loc;
    e->next = idx->buckets[b];
    idx->buckets[b] = e;
    idx->count++;
    return NOSQLITE_OK;
}

int primary_index_get(const PrimaryIndex *idx, const Uuid *id, RecordLocation *out) {
    if (idx == NULL || id == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    size_t b = hash_uuid(id) % idx->bucket_count;
    for (const Entry *e = idx->buckets[b]; e != NULL; e = e->next) {
        if (uuid_equals(&e->id, id)) {
            if (out != NULL) {
                *out = e->loc;
            }
            return NOSQLITE_OK;
        }
    }
    return NOSQLITE_ERR_NOT_FOUND;
}

int primary_index_remove(PrimaryIndex *idx, const Uuid *id) {
    if (idx == NULL || id == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    size_t b = hash_uuid(id) % idx->bucket_count;
    Entry **link = &idx->buckets[b];
    while (*link != NULL) {
        Entry *e = *link;
        if (uuid_equals(&e->id, id)) {
            *link = e->next;
            free(e);
            idx->count--;
            return NOSQLITE_OK;
        }
        link = &e->next;
    }
    return NOSQLITE_ERR_NOT_FOUND;
}

size_t primary_index_count(const PrimaryIndex *idx) {
    return idx == NULL ? 0 : idx->count;
}
