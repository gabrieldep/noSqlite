#include "secondary_index.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../errors/storage_error.h"
#include "../../query/path.h"
#include "../util/buf.h"

#define SL_MAX_LEVEL 24

typedef struct SLNode {
    uint8_t *key;
    uint32_t key_len;
    RecordLocation loc;
    struct SLNode *prev; /* level 0, NULL for the first node */
    int level;
    struct SLNode *next[];
} SLNode;

struct SecondaryIndex {
    IndexSpec spec;
    char **fields;
    size_t *field_lens;
    int *dirs;
    size_t nfields;
    SLNode *head;
    SLNode *tail;
    int level;
    size_t count;
    bool multikey;
    uint64_t rng;
};

/* ---- specs and key sets ------------------------------------------------------- */

void index_spec_free(IndexSpec *s) {
    if (s != NULL) {
        free(s->name);
        bson_doc_free(&s->key);
        s->name = NULL;
    }
}

int index_spec_copy(IndexSpec *dst, const IndexSpec *src) {
    memset(dst, 0, sizeof(*dst));
    size_t n = strlen(src->name) + 1;
    dst->name = malloc(n);
    if (dst->name == NULL || bson_doc_copy(&dst->key, src->key.data, src->key.len) != NOSQLITE_OK) {
        free(dst->name);
        dst->name = NULL;
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    memcpy(dst->name, src->name, n);
    dst->unique = src->unique;
    dst->sparse = src->sparse;
    return NOSQLITE_OK;
}

int index_default_name(const uint8_t *key, size_t len, char **out) {
    Buf b;
    buf_init(&b);
    BsonIter it;
    bson_iter_init(&it, key, len);
    bool first = true;
    while (bson_iter_next(&it)) {
        if (!first) {
            buf_putc(&b, '_');
        }
        first = false;
        buf_append(&b, it.key, it.key_len);
        buf_putc(&b, '_');
        int64_t dir = 1;
        bson_as_int64(&it.value, &dir);
        buf_printf(&b, "%lld", (long long)dir);
    }
    if (buf_cstr(&b) == NULL) {
        buf_free(&b);
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    *out = (char *)buf_detach(&b, NULL);
    return NOSQLITE_OK;
}

void keyset_free(KeySet *ks) {
    if (ks == NULL) {
        return;
    }
    for (size_t i = 0; i < ks->n; i++) {
        bson_doc_free(&ks->keys[i]);
    }
    free(ks->keys);
    ks->keys = NULL;
    ks->n = ks->cap = 0;
}

static int keyset_add(KeySet *ks, BsonDoc *key) {
    if (ks->n == ks->cap) {
        size_t cap = ks->cap ? ks->cap * 2 : 4;
        BsonDoc *grown = realloc(ks->keys, cap * sizeof(BsonDoc));
        if (grown == NULL) {
            return NOSQLITE_ERR_OUT_OF_MEMORY;
        }
        ks->keys = grown;
        ks->cap = cap;
    }
    ks->keys[ks->n++] = *key;
    key->data = NULL;
    key->len = 0;
    return NOSQLITE_OK;
}

/* ---- comparison ----------------------------------------------------------------- */

static int key_cmp(const SecondaryIndex *si, const uint8_t *a, size_t alen, const uint8_t *b, size_t blen) {
    BsonIter ia, ib;
    bson_iter_init(&ia, a, alen);
    bson_iter_init(&ib, b, blen);
    for (size_t i = 0; i < si->nfields; i++) {
        bool ha = bson_iter_next(&ia), hb = bson_iter_next(&ib);
        if (!ha || !hb) {
            return ha == hb ? 0 : (ha ? 1 : -1);
        }
        int c = bson_compare(&ia.value, &ib.value);
        if (c != 0) {
            return si->dirs[i] > 0 ? c : -c;
        }
    }
    return 0;
}

static int loc_cmp(RecordLocation a, RecordLocation b) {
    if (a.page_id != b.page_id) {
        return a.page_id < b.page_id ? -1 : 1;
    }
    return a.slot < b.slot ? -1 : (a.slot > b.slot ? 1 : 0);
}

static int entry_cmp(const SecondaryIndex *si, const SLNode *n, const uint8_t *key, size_t key_len,
                     RecordLocation loc) {
    int c = key_cmp(si, n->key, n->key_len, key, key_len);
    return c != 0 ? c : loc_cmp(n->loc, loc);
}

static BsonValue first_value(const SLNode *n) {
    BsonIter it;
    bson_iter_init(&it, n->key, n->key_len);
    bson_iter_next(&it);
    return it.value;
}

/* Index-order comparison of a node's first field with a probe value. */
static int first_cmp(const SecondaryIndex *si, const SLNode *n, const BsonValue *probe) {
    BsonValue v = first_value(n);
    int c = bson_compare(&v, probe);
    return si->dirs[0] > 0 ? c : -c;
}

/* ---- skip list -------------------------------------------------------------------- */

static int random_level(SecondaryIndex *si) {
    int level = 1;
    for (;;) {
        si->rng ^= si->rng << 13;
        si->rng ^= si->rng >> 7;
        si->rng ^= si->rng << 17;
        if ((si->rng & 3) != 0 || level >= SL_MAX_LEVEL) {
            return level;
        }
        level++;
    }
}

SecondaryIndex *sindex_create(const IndexSpec *spec) {
    SecondaryIndex *si = calloc(1, sizeof(SecondaryIndex));
    if (si == NULL) {
        return NULL;
    }
    if (index_spec_copy(&si->spec, spec) != NOSQLITE_OK) {
        free(si);
        return NULL;
    }
    size_t n = bson_count_keys(si->spec.key.data, si->spec.key.len);
    si->fields = calloc(n + 1, sizeof(char *));
    si->field_lens = calloc(n + 1, sizeof(size_t));
    si->dirs = calloc(n + 1, sizeof(int));
    si->head = calloc(1, sizeof(SLNode) + SL_MAX_LEVEL * sizeof(SLNode *));
    if (si->fields == NULL || si->field_lens == NULL || si->dirs == NULL || si->head == NULL) {
        sindex_destroy(si);
        return NULL;
    }
    si->head->level = SL_MAX_LEVEL;
    si->level = 1;
    si->rng = 0x9E3779B97F4A7C15ULL ^ (uint64_t)(uintptr_t)si;
    BsonIter it;
    bson_iter_init(&it, si->spec.key.data, si->spec.key.len);
    while (bson_iter_next(&it)) {
        si->fields[si->nfields] = (char *)it.key; /* points into spec.key */
        si->field_lens[si->nfields] = it.key_len;
        si->dirs[si->nfields] = bson_as_double(&it.value) < 0 ? -1 : 1;
        si->nfields++;
    }
    return si;
}

void sindex_destroy(SecondaryIndex *si) {
    if (si == NULL) {
        return;
    }
    SLNode *n = si->head != NULL ? si->head->next[0] : NULL;
    while (n != NULL) {
        SLNode *next = n->next[0];
        free(n);
        n = next;
    }
    free(si->head);
    free(si->fields);
    free(si->field_lens);
    free(si->dirs);
    index_spec_free(&si->spec);
    free(si);
}

const IndexSpec *sindex_spec(const SecondaryIndex *si) {
    return &si->spec;
}

size_t sindex_entry_count(const SecondaryIndex *si) {
    return si->count;
}

bool sindex_is_multikey(const SecondaryIndex *si) {
    return si->multikey;
}

int sindex_direction(const SecondaryIndex *si, size_t field) {
    return field < si->nfields ? si->dirs[field] : 1;
}

size_t sindex_field_count(const SecondaryIndex *si) {
    return si->nfields;
}

const char *sindex_field(const SecondaryIndex *si, size_t field) {
    return field < si->nfields ? si->fields[field] : NULL;
}

static int insert_entry(SecondaryIndex *si, const BsonDoc *key, RecordLocation loc) {
    SLNode *update[SL_MAX_LEVEL];
    SLNode *x = si->head;
    for (int i = si->level - 1; i >= 0; i--) {
        while (x->next[i] != NULL && entry_cmp(si, x->next[i], key->data, key->len, loc) < 0) {
            x = x->next[i];
        }
        update[i] = x;
    }
    SLNode *same = x->next[0];
    if (same != NULL && entry_cmp(si, same, key->data, key->len, loc) == 0) {
        return NOSQLITE_OK; /* already there */
    }
    int level = random_level(si);
    if (level > si->level) {
        for (int i = si->level; i < level; i++) {
            update[i] = si->head;
        }
        si->level = level;
    }
    SLNode *node = malloc(sizeof(SLNode) + (size_t)level * sizeof(SLNode *) + key->len);
    if (node == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    node->key = (uint8_t *)&node->next[level];
    memcpy(node->key, key->data, key->len);
    node->key_len = (uint32_t)key->len;
    node->loc = loc;
    node->level = level;
    for (int i = 0; i < level; i++) {
        node->next[i] = update[i]->next[i];
        update[i]->next[i] = node;
    }
    node->prev = update[0] == si->head ? NULL : update[0];
    if (node->next[0] != NULL) {
        node->next[0]->prev = node;
    } else {
        si->tail = node;
    }
    si->count++;
    return NOSQLITE_OK;
}

static void remove_entry(SecondaryIndex *si, const BsonDoc *key, RecordLocation loc) {
    SLNode *update[SL_MAX_LEVEL];
    SLNode *x = si->head;
    for (int i = si->level - 1; i >= 0; i--) {
        while (x->next[i] != NULL && entry_cmp(si, x->next[i], key->data, key->len, loc) < 0) {
            x = x->next[i];
        }
        update[i] = x;
    }
    SLNode *node = x->next[0];
    if (node == NULL || entry_cmp(si, node, key->data, key->len, loc) != 0) {
        return;
    }
    for (int i = 0; i < node->level; i++) {
        update[i]->next[i] = node->next[i];
    }
    if (node->next[0] != NULL) {
        node->next[0]->prev = node->prev;
    } else {
        si->tail = node->prev;
    }
    while (si->level > 1 && si->head->next[si->level - 1] == NULL) {
        si->level--;
    }
    free(node);
    si->count--;
}

int sindex_insert(SecondaryIndex *si, const KeySet *keys, RecordLocation loc) {
    for (size_t i = 0; i < keys->n; i++) {
        int rc = insert_entry(si, &keys->keys[i], loc);
        if (rc != NOSQLITE_OK) {
            for (size_t j = 0; j < i; j++) {
                remove_entry(si, &keys->keys[j], loc);
            }
            return rc;
        }
    }
    if (keys->n > 1) {
        si->multikey = true;
    }
    return NOSQLITE_OK;
}

void sindex_remove(SecondaryIndex *si, const KeySet *keys, RecordLocation loc) {
    for (size_t i = 0; i < keys->n; i++) {
        remove_entry(si, &keys->keys[i], loc);
    }
}

const BsonDoc *sindex_find_duplicate(const SecondaryIndex *si, const KeySet *keys, RecordLocation self,
                                     bool has_self) {
    RecordLocation lowest = {0, 0};
    for (size_t k = 0; k < keys->n; k++) {
        const BsonDoc *key = &keys->keys[k];
        SLNode *x = si->head;
        for (int i = si->level - 1; i >= 0; i--) {
            while (x->next[i] != NULL && entry_cmp(si, x->next[i], key->data, key->len, lowest) < 0) {
                x = x->next[i];
            }
        }
        for (SLNode *n = x->next[0]; n != NULL && key_cmp(si, n->key, n->key_len, key->data, key->len) == 0;
             n = n->next[0]) {
            if (!has_self || loc_cmp(n->loc, self) != 0) {
                return key;
            }
        }
    }
    return NULL;
}

/* ---- key generation ----------------------------------------------------------------- */

typedef struct FieldValues {
    BsonValue *vals;
    size_t n, cap;
    bool from_array; /* reached through an array */
    bool all_missing;
    bool oom;
} FieldValues;

static bool collect_value(const BsonValue *v, bool from_array, void *ctx) {
    FieldValues *fv = ctx;
    BsonValue cand;
    if (v == NULL) {
        cand = bson_null();
    } else if (v->type == BSON_TYPE_ARRAY && !from_array) {
        fv->all_missing = false;
        if (!bson_is_empty(v->v.doc.data, v->v.doc.len)) {
            fv->from_array = true;
            return false; /* the elements were visited already */
        }
        cand.type = BSON_TYPE_UNDEFINED; /* [] is indexed as undefined */
        cand.v.i64 = 0;
    } else {
        fv->all_missing = false;
        cand = *v;
        fv->from_array = fv->from_array || from_array;
    }
    for (size_t i = 0; i < fv->n; i++) {
        if (bson_type_rank(fv->vals[i].type) == bson_type_rank(cand.type) && bson_compare(&fv->vals[i], &cand) == 0) {
            return false; /* duplicate in the same document */
        }
    }
    if (fv->n == fv->cap) {
        size_t cap = fv->cap ? fv->cap * 2 : 4;
        BsonValue *grown = realloc(fv->vals, cap * sizeof(BsonValue));
        if (grown == NULL) {
            fv->oom = true;
            return true;
        }
        fv->vals = grown;
        fv->cap = cap;
    }
    fv->vals[fv->n++] = cand;
    return false;
}

int sindex_doc_keys(const SecondaryIndex *si, const uint8_t *doc, size_t len, KeySet *out, NsError *err) {
    memset(out, 0, sizeof(*out));
    FieldValues *fields = calloc(si->nfields, sizeof(FieldValues));
    if (fields == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    int rc = NOSQLITE_OK;
    size_t array_field = si->nfields; /* the one field allowed to be an array */
    bool all_missing = true;
    for (size_t f = 0; f < si->nfields && rc == NOSQLITE_OK; f++) {
        fields[f].all_missing = true;
        path_any(doc, len, si->fields[f], si->field_lens[f], 0, collect_value, &fields[f]);
        if (fields[f].oom) {
            rc = ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        } else if (fields[f].from_array && fields[f].n > 1) {
            if (array_field != si->nfields) {
                rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_CANNOT_INDEX_PARALLEL_ARRAYS,
                              "cannot index parallel arrays [%s] [%s]", si->fields[array_field], si->fields[f]);
            }
            array_field = f;
        }
        all_missing = all_missing && fields[f].all_missing;
    }
    if (rc == NOSQLITE_OK && !(si->spec.sparse && all_missing)) {
        size_t variants = array_field < si->nfields ? fields[array_field].n : 1;
        for (size_t k = 0; k < variants && rc == NOSQLITE_OK; k++) {
            BsonBuilder b;
            bson_builder_init(&b);
            b.is_array[0] = 1; /* keys "0", "1", ... */
            for (size_t f = 0; f < si->nfields; f++) {
                bson_append_value(&b, NULL, &fields[f].vals[f == array_field ? k : 0]);
            }
            BsonDoc key = {0};
            rc = bson_builder_finish(&b, &key);
            bson_builder_free(&b);
            if (rc == NOSQLITE_OK) {
                rc = keyset_add(out, &key);
            }
            bson_doc_free(&key);
            if (rc != NOSQLITE_OK) {
                ns_error_from_rc(err, rc);
            }
        }
    }
    for (size_t f = 0; f < si->nfields; f++) {
        free(fields[f].vals);
    }
    free(fields);
    if (rc != NOSQLITE_OK) {
        keyset_free(out);
    }
    return rc;
}

/* ---- range scans -------------------------------------------------------------------- */

static SLNode *seek_first(const SecondaryIndex *si, const BsonValue *probe, bool inclusive) {
    SLNode *x = si->head;
    for (int i = si->level - 1; i >= 0; i--) {
        while (x->next[i] != NULL) {
            int c = first_cmp(si, x->next[i], probe);
            if (c < 0 || (c == 0 && !inclusive)) {
                x = x->next[i];
            } else {
                break;
            }
        }
    }
    return x->next[0];
}

static SLNode *seek_last(const SecondaryIndex *si, const BsonValue *probe, bool inclusive) {
    SLNode *x = si->head;
    for (int i = si->level - 1; i >= 0; i--) {
        while (x->next[i] != NULL) {
            int c = first_cmp(si, x->next[i], probe);
            if (c < 0 || (c == 0 && inclusive)) {
                x = x->next[i];
            } else {
                break;
            }
        }
    }
    return x == si->head ? NULL : x;
}

/* <0: before the type bracket in index order, 0 inside, >0 after. */
static int bracket_pos(const SecondaryIndex *si, const SLNode *n, int rank) {
    if (rank == -2) {
        return 0;
    }
    BsonValue v = first_value(n);
    int r = bson_type_rank(v.type);
    int c = r < rank ? -1 : (r > rank ? 1 : 0);
    return si->dirs[0] > 0 ? c : -c;
}

int sindex_scan(const SecondaryIndex *si, const IndexRange *range, bool reverse, IndexVisitor fn, void *ctx,
                uint64_t *keys_examined) {
    int dir = si->dirs[0];
    /* Bounds in index order. */
    const BsonValue *start = dir > 0 ? range->lo : range->hi;
    bool start_incl = dir > 0 ? range->lo_inclusive : range->hi_inclusive;
    const BsonValue *end = dir > 0 ? range->hi : range->lo;
    bool end_incl = dir > 0 ? range->hi_inclusive : range->lo_inclusive;

    if (!reverse) {
        SLNode *n = start != NULL ? seek_first(si, start, start_incl) : si->head->next[0];
        for (; n != NULL; n = n->next[0]) {
            if (end != NULL) {
                int c = first_cmp(si, n, end);
                if (c > 0 || (c == 0 && !end_incl)) {
                    break;
                }
            }
            int b = bracket_pos(si, n, range->bracket_rank);
            if (b > 0) {
                break;
            }
            if (b < 0) {
                continue;
            }
            if (keys_examined != NULL) {
                (*keys_examined)++;
            }
            if (fn(n->loc, ctx) != 0) {
                break;
            }
        }
    } else {
        SLNode *n = end != NULL ? seek_last(si, end, end_incl) : si->tail;
        for (; n != NULL; n = n->prev) {
            if (start != NULL) {
                int c = first_cmp(si, n, start);
                if (c < 0 || (c == 0 && !start_incl)) {
                    break;
                }
            }
            int b = bracket_pos(si, n, range->bracket_rank);
            if (b < 0) {
                break;
            }
            if (b > 0) {
                continue;
            }
            if (keys_examined != NULL) {
                (*keys_examined)++;
            }
            if (fn(n->loc, ctx) != 0) {
                break;
            }
        }
    }
    return NOSQLITE_OK;
}
