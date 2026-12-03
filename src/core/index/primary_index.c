#include "primary_index.h"

#include <stdlib.h>
#include <string.h>

#include "../../bson/bson.h"
#include "../../errors/storage_error.h"

#define INITIAL_BUCKETS 64

typedef struct Entry {
    struct Entry *next;
    uint64_t hash;
    RecordLocation loc;
    uint32_t key_len;
    uint8_t key[]; /* canonical key bytes */
} Entry;

struct PrimaryIndex {
    Entry **buckets;
    size_t bucket_count;
    size_t count;
};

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
            size_t b = (size_t)(e->hash % new_count);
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

static Entry **find_link(const PrimaryIndex *idx, const uint8_t *key, size_t key_len, uint64_t hash) {
    Entry **link = &idx->buckets[hash % idx->bucket_count];
    while (*link != NULL) {
        Entry *e = *link;
        if (e->hash == hash && e->key_len == key_len && memcmp(e->key, key, key_len) == 0) {
            return link;
        }
        link = &e->next;
    }
    return link;
}

int primary_index_put(PrimaryIndex *idx, const uint8_t *key, size_t key_len, RecordLocation loc) {
    if (idx == NULL || key == NULL || key_len == 0 || key_len > UINT32_MAX) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    uint64_t hash = bson_hash(key, key_len);
    Entry **link = find_link(idx, key, key_len, hash);
    if (*link != NULL) {
        (*link)->loc = loc;
        return NOSQLITE_OK;
    }
    if ((idx->count + 1) * 4 > idx->bucket_count * 3) {
        int rc = grow(idx);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    Entry *e = malloc(sizeof(Entry) + key_len);
    if (e == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    e->hash = hash;
    e->loc = loc;
    e->key_len = (uint32_t)key_len;
    memcpy(e->key, key, key_len);
    size_t b = (size_t)(hash % idx->bucket_count);
    e->next = idx->buckets[b];
    idx->buckets[b] = e;
    idx->count++;
    return NOSQLITE_OK;
}

int primary_index_get(const PrimaryIndex *idx, const uint8_t *key, size_t key_len, RecordLocation *out) {
    if (idx == NULL || key == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    Entry **link = find_link(idx, key, key_len, bson_hash(key, key_len));
    if (*link == NULL) {
        return NOSQLITE_ERR_NOT_FOUND;
    }
    if (out != NULL) {
        *out = (*link)->loc;
    }
    return NOSQLITE_OK;
}

int primary_index_remove(PrimaryIndex *idx, const uint8_t *key, size_t key_len) {
    if (idx == NULL || key == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    Entry **link = find_link(idx, key, key_len, bson_hash(key, key_len));
    if (*link == NULL) {
        return NOSQLITE_ERR_NOT_FOUND;
    }
    Entry *e = *link;
    *link = e->next;
    free(e);
    idx->count--;
    return NOSQLITE_OK;
}

size_t primary_index_count(const PrimaryIndex *idx) {
    return idx == NULL ? 0 : idx->count;
}
