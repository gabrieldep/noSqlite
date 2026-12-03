#include "sort.h"

#include <stdlib.h>
#include <string.h>

#include "../errors/storage_error.h"
#include "path.h"

void sort_spec_free(SortSpec *s) {
    if (s == NULL) {
        return;
    }
    for (size_t i = 0; i < s->n; i++) {
        free(s->keys[i].path);
    }
    free(s->keys);
    s->keys = NULL;
    s->n = 0;
    s->natural = 0;
}

int sort_spec_parse(const uint8_t *spec, size_t len, SortSpec *out, NsError *err) {
    memset(out, 0, sizeof(*out));
    if (spec == NULL || len == 0) {
        return NOSQLITE_OK;
    }
    BsonIter it;
    if (!bson_iter_init(&it, spec, len)) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE, "invalid sort document");
    }
    size_t count = bson_count_keys(spec, len);
    if (count == 0) {
        return NOSQLITE_OK;
    }
    out->keys = calloc(count, sizeof(SortKey));
    if (out->keys == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    while (bson_iter_next(&it)) {
        int64_t dir = 0;
        if (it.value.type == BSON_TYPE_DOCUMENT) {
            BsonValue meta;
            if (bson_find(it.value.v.doc.data, it.value.v.doc.len, "$meta", &meta)) {
                sort_spec_free(out);
                return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_NOT_IMPLEMENTED,
                                "$meta sort is not supported by noSqlite");
            }
        }
        if (!bson_is_number(&it.value) || !bson_as_int64(&it.value, &dir) || (dir != 1 && dir != -1)) {
            sort_spec_free(out);
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 15975,
                            "$sort key ordering must be 1 (for ascending) or -1 (for descending)");
        }
        if (strcmp(it.key, "$natural") == 0) {
            if (count != 1) {
                sort_spec_free(out);
                return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE,
                                "$natural cannot be combined with other sort keys");
            }
            out->natural = (int)dir;
            continue;
        }
        if (it.key_len == 0 || it.key[0] == '$' || it.key[0] == '.' || it.key[it.key_len - 1] == '.') {
            sort_spec_free(out);
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE, "invalid sort key: '%s'", it.key);
        }
        SortKey *k = &out->keys[out->n];
        k->path = malloc(it.key_len + 1);
        if (k->path == NULL) {
            sort_spec_free(out);
            return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        }
        memcpy(k->path, it.key, it.key_len + 1);
        k->len = it.key_len;
        k->dir = (int)dir;
        out->n++;
    }
    return NOSQLITE_OK;
}

typedef struct KeyCtx {
    BsonValue best;
    bool have;
    int dir;
} KeyCtx;

static bool key_cb(const BsonValue *v, bool from_array, void *ctx) {
    KeyCtx *k = ctx;
    BsonValue cand;
    if (v == NULL) {
        cand = bson_null();
    } else if (v->type == BSON_TYPE_ARRAY && !from_array) {
        if (!bson_is_empty(v->v.doc.data, v->v.doc.len)) {
            return false; /* its elements were already visited */
        }
        cand.type = BSON_TYPE_UNDEFINED; /* [] sorts below null */
        cand.v.i64 = 0;
    } else {
        cand = *v;
    }
    if (!k->have || (k->dir > 0 ? bson_compare(&cand, &k->best) < 0 : bson_compare(&cand, &k->best) > 0)) {
        k->best = cand;
        k->have = true;
    }
    return false;
}

BsonValue sort_key_value(const SortKey *key, const uint8_t *doc, size_t len) {
    KeyCtx k = {.have = false, .dir = key->dir};
    path_any(doc, len, key->path, key->len, 0, key_cb, &k);
    return k.have ? k.best : bson_null();
}

int sort_compare_docs(const SortSpec *s, const uint8_t *a, size_t alen, const uint8_t *b, size_t blen) {
    for (size_t i = 0; i < s->n; i++) {
        BsonValue x = sort_key_value(&s->keys[i], a, alen);
        BsonValue y = sort_key_value(&s->keys[i], b, blen);
        int c = bson_compare(&x, &y);
        if (c != 0) {
            return s->keys[i].dir > 0 ? c : -c;
        }
    }
    return 0;
}

typedef struct SortCtx {
    const SortSpec *spec;
    BsonValue *keys; /* n docs x spec->n keys */
} SortCtx;

static int cmp_rows(const SortCtx *ctx, size_t a, size_t b) {
    size_t nk = ctx->spec->n;
    for (size_t i = 0; i < nk; i++) {
        int c = bson_compare(&ctx->keys[a * nk + i], &ctx->keys[b * nk + i]);
        if (c != 0) {
            return ctx->spec->keys[i].dir > 0 ? c : -c;
        }
    }
    return a < b ? -1 : (a > b ? 1 : 0); /* stability */
}

static void merge_sort(const SortCtx *ctx, size_t *idx, size_t *tmp, size_t n) {
    if (n < 2) {
        return;
    }
    size_t mid = n / 2;
    merge_sort(ctx, idx, tmp, mid);
    merge_sort(ctx, idx + mid, tmp, n - mid);
    size_t i = 0, j = mid, k = 0;
    while (i < mid && j < n) {
        tmp[k++] = cmp_rows(ctx, idx[i], idx[j]) <= 0 ? idx[i++] : idx[j++];
    }
    while (i < mid) {
        tmp[k++] = idx[i++];
    }
    while (j < n) {
        tmp[k++] = idx[j++];
    }
    memcpy(idx, tmp, n * sizeof(size_t));
}

int sort_docs(const SortSpec *s, BsonDoc *docs, size_t n) {
    if (s->natural == -1) {
        for (size_t i = 0; i < n / 2; i++) {
            BsonDoc t = docs[i];
            docs[i] = docs[n - 1 - i];
            docs[n - 1 - i] = t;
        }
        return NOSQLITE_OK;
    }
    if (s->n == 0 || n < 2) {
        return NOSQLITE_OK;
    }
    SortCtx ctx = {.spec = s, .keys = malloc(n * s->n * sizeof(BsonValue))};
    size_t *idx = malloc(n * sizeof(size_t));
    size_t *tmp = malloc(n * sizeof(size_t));
    BsonDoc *out = malloc(n * sizeof(BsonDoc));
    if (ctx.keys == NULL || idx == NULL || tmp == NULL || out == NULL) {
        free(ctx.keys);
        free(idx);
        free(tmp);
        free(out);
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    for (size_t d = 0; d < n; d++) {
        idx[d] = d;
        for (size_t k = 0; k < s->n; k++) {
            ctx.keys[d * s->n + k] = sort_key_value(&s->keys[k], docs[d].data, docs[d].len);
        }
    }
    merge_sort(&ctx, idx, tmp, n);
    for (size_t d = 0; d < n; d++) {
        out[d] = docs[idx[d]];
    }
    memcpy(docs, out, n * sizeof(BsonDoc));
    free(ctx.keys);
    free(idx);
    free(tmp);
    free(out);
    return NOSQLITE_OK;
}
