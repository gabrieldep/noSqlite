#include "bson.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/util/bytes.h"
#include "../errors/storage_error.h"

/* ---- owned documents and small helpers -------------------------------- */

void bson_doc_free(BsonDoc *d) {
    if (d != NULL) {
        free(d->data);
        d->data = NULL;
        d->len = 0;
    }
}

int bson_doc_copy(BsonDoc *dst, const uint8_t *data, size_t len) {
    uint8_t *p = malloc(len ? len : 1);
    if (p == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    if (len > 0) {
        memcpy(p, data, len);
    }
    dst->data = p;
    dst->len = len;
    return NOSQLITE_OK;
}

BsonValue bson_string(const char *s) {
    return bson_string_n(s, strlen(s));
}

BsonValue bson_string_n(const char *s, size_t len) {
    BsonValue v;
    v.type = BSON_TYPE_STRING;
    v.v.str.data = s;
    v.v.str.len = (uint32_t)len;
    return v;
}

BsonValue bson_document_value(const uint8_t *doc, size_t len, bool is_array) {
    BsonValue v;
    v.type = is_array ? BSON_TYPE_ARRAY : BSON_TYPE_DOCUMENT;
    v.v.doc.data = doc;
    v.v.doc.len = (uint32_t)len;
    return v;
}

uint32_t bson_declared_len(const uint8_t *data) {
    return get_u32(data);
}

/* ---- parsing ------------------------------------------------------------ */

/* Parses one value of `type` starting at data[pos]; `end` is the offset of
 * the enclosing document's terminator, which no value may reach into. */
static bool parse_value(uint8_t type, const uint8_t *data, uint32_t pos, uint32_t end, BsonValue *out,
                        uint32_t *size) {
    if (pos > end) {
        return false;
    }
    uint32_t avail = end - pos;
    const uint8_t *p = data + pos;
    out->type = type;
    switch (type) {
        case BSON_TYPE_DOUBLE: {
            if (avail < 8) return false;
            uint64_t bits = get_u64(p);
            memcpy(&out->v.dbl, &bits, sizeof(bits));
            *size = 8;
            return true;
        }
        case BSON_TYPE_STRING:
        case BSON_TYPE_CODE:
        case BSON_TYPE_SYMBOL: {
            if (avail < 4) return false;
            int32_t n = (int32_t)get_u32(p);
            if (n < 1 || (uint32_t)n > avail - 4 || p[4 + n - 1] != 0) return false;
            out->v.str.data = (const char *)(p + 4);
            out->v.str.len = (uint32_t)n - 1;
            *size = 4 + (uint32_t)n;
            return true;
        }
        case BSON_TYPE_DOCUMENT:
        case BSON_TYPE_ARRAY: {
            if (avail < 5) return false;
            int32_t n = (int32_t)get_u32(p);
            if (n < 5 || (uint32_t)n > avail || p[n - 1] != 0) return false;
            out->v.doc.data = p;
            out->v.doc.len = (uint32_t)n;
            *size = (uint32_t)n;
            return true;
        }
        case BSON_TYPE_BINARY: {
            if (avail < 5) return false;
            int32_t n = (int32_t)get_u32(p);
            if (n < 0 || (uint32_t)n > avail - 5) return false;
            out->v.bin.subtype = p[4];
            out->v.bin.data = p + 5;
            out->v.bin.len = (uint32_t)n;
            *size = 5 + (uint32_t)n;
            return true;
        }
        case BSON_TYPE_UNDEFINED:
        case BSON_TYPE_NULL:
        case BSON_TYPE_MINKEY:
        case BSON_TYPE_MAXKEY:
            out->v.i64 = 0;
            *size = 0;
            return true;
        case BSON_TYPE_OID:
            if (avail < BSON_OID_SIZE) return false;
            memcpy(out->v.oid, p, BSON_OID_SIZE);
            *size = BSON_OID_SIZE;
            return true;
        case BSON_TYPE_BOOL:
            if (avail < 1 || p[0] > 1) return false;
            out->v.boolean = p[0] == 1;
            *size = 1;
            return true;
        case BSON_TYPE_DATETIME:
        case BSON_TYPE_INT64:
            if (avail < 8) return false;
            out->v.i64 = (int64_t)get_u64(p);
            *size = 8;
            return true;
        case BSON_TYPE_REGEX: {
            const uint8_t *nul1 = memchr(p, 0, avail);
            if (nul1 == NULL) return false;
            uint32_t used = (uint32_t)(nul1 - p) + 1;
            const uint8_t *nul2 = memchr(p + used, 0, avail - used);
            if (nul2 == NULL) return false;
            out->v.regex.pattern = (const char *)p;
            out->v.regex.options = (const char *)(p + used);
            *size = (uint32_t)(nul2 - p) + 1;
            return true;
        }
        case BSON_TYPE_DBPOINTER: {
            if (avail < 4) return false;
            int32_t n = (int32_t)get_u32(p);
            if (n < 1 || (uint32_t)n > avail - 4 || p[4 + n - 1] != 0) return false;
            if (avail - 4 - (uint32_t)n < BSON_OID_SIZE) return false;
            out->v.dbptr.ns = (const char *)(p + 4);
            out->v.dbptr.ns_len = (uint32_t)n - 1;
            memcpy(out->v.dbptr.oid, p + 4 + n, BSON_OID_SIZE);
            *size = 4 + (uint32_t)n + BSON_OID_SIZE;
            return true;
        }
        case BSON_TYPE_CODEWSCOPE: {
            if (avail < 14) return false;
            int32_t total = (int32_t)get_u32(p);
            if (total < 14 || (uint32_t)total > avail) return false;
            int32_t n = (int32_t)get_u32(p + 4);
            if (n < 1 || (int64_t)n > (int64_t)total - 13 || p[8 + n - 1] != 0) return false;
            const uint8_t *scope = p + 8 + n;
            int32_t m = (int32_t)get_u32(scope);
            if (m < 5 || (int64_t)8 + n + m != total || scope[m - 1] != 0) return false;
            out->v.codews.code = (const char *)(p + 8);
            out->v.codews.code_len = (uint32_t)n - 1;
            out->v.codews.scope = scope;
            out->v.codews.scope_len = (uint32_t)m;
            *size = (uint32_t)total;
            return true;
        }
        case BSON_TYPE_INT32:
            if (avail < 4) return false;
            out->v.i32 = (int32_t)get_u32(p);
            *size = 4;
            return true;
        case BSON_TYPE_TIMESTAMP:
            if (avail < 8) return false;
            out->v.ts.increment = get_u32(p);
            out->v.ts.seconds = get_u32(p + 4);
            *size = 8;
            return true;
        case BSON_TYPE_DECIMAL128:
            if (avail < BSON_DEC128_SIZE) return false;
            memcpy(out->v.dec128, p, BSON_DEC128_SIZE);
            *size = BSON_DEC128_SIZE;
            return true;
        default:
            return false;
    }
}

bool bson_iter_init(BsonIter *it, const uint8_t *data, size_t len) {
    memset(it, 0, sizeof(*it));
    if (data == NULL || len < 5) {
        it->error = true;
        return false;
    }
    int32_t n = (int32_t)get_u32(data);
    if (n < 5 || (size_t)n > len || data[n - 1] != 0) {
        it->error = true;
        return false;
    }
    it->data = data;
    it->len = (uint32_t)n;
    it->pos = 4;
    return true;
}

bool bson_iter_init_value(BsonIter *it, const BsonValue *container) {
    if (container == NULL ||
        (container->type != BSON_TYPE_DOCUMENT && container->type != BSON_TYPE_ARRAY)) {
        memset(it, 0, sizeof(*it));
        it->error = true;
        return false;
    }
    return bson_iter_init(it, container->v.doc.data, container->v.doc.len);
}

bool bson_iter_next(BsonIter *it) {
    if (it->data == NULL || it->error) {
        return false;
    }
    uint32_t end = it->len - 1; /* the terminator */
    if (it->pos >= end) {
        return false;
    }
    uint32_t start = it->pos;
    uint8_t type = it->data[start];
    if (type == 0) {
        it->error = true;
        return false;
    }
    uint32_t kstart = start + 1;
    const uint8_t *nul = memchr(it->data + kstart, 0, end - kstart);
    if (nul == NULL) {
        it->error = true;
        return false;
    }
    uint32_t kend = (uint32_t)(nul - it->data);
    uint32_t vpos = kend + 1;
    uint32_t size = 0;
    if (!parse_value(type, it->data, vpos, end, &it->value, &size)) {
        it->error = true;
        return false;
    }
    it->key = (const char *)(it->data + kstart);
    it->key_len = kend - kstart;
    it->elem = it->data + start;
    it->elem_len = vpos + size - start;
    it->pos = vpos + size;
    return true;
}

/* ---- validation ---------------------------------------------------------- */

static int validate_level(const uint8_t *data, uint32_t len, int depth) {
    if (depth > BSON_MAX_DEPTH) {
        return NOSQLITE_ERR_DOC_INVALID;
    }
    BsonIter it;
    if (!bson_iter_init(&it, data, len) || it.len != len) {
        return NOSQLITE_ERR_DOC_INVALID;
    }
    while (bson_iter_next(&it)) {
        const BsonValue *v = &it.value;
        int rc = NOSQLITE_OK;
        switch (v->type) {
            case BSON_TYPE_DOCUMENT:
            case BSON_TYPE_ARRAY:
                rc = validate_level(v->v.doc.data, v->v.doc.len, depth + 1);
                break;
            case BSON_TYPE_CODEWSCOPE:
                rc = validate_level(v->v.codews.scope, v->v.codews.scope_len, depth + 1);
                break;
            case BSON_TYPE_BINARY:
                /* The old binary subtype repeats the length inside the payload. */
                if (v->v.bin.subtype == BSON_SUBTYPE_BINARY_OLD &&
                    (v->v.bin.len < 4 || get_u32(v->v.bin.data) != v->v.bin.len - 4)) {
                    rc = NOSQLITE_ERR_DOC_INVALID;
                }
                break;
            default:
                break;
        }
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    if (it.error || it.pos != it.len - 1) {
        return NOSQLITE_ERR_DOC_INVALID;
    }
    return NOSQLITE_OK;
}

int bson_validate(const uint8_t *data, size_t len, size_t max_size) {
    if (data == NULL || len < 5) {
        return NOSQLITE_ERR_DOC_INVALID;
    }
    if (max_size != 0 && len > max_size) {
        return NOSQLITE_ERR_DOC_TOO_LARGE;
    }
    if (len > INT32_MAX || bson_declared_len(data) != len) {
        return NOSQLITE_ERR_DOC_INVALID;
    }
    return validate_level(data, (uint32_t)len, 1);
}

/* ---- lookup -------------------------------------------------------------- */

bool bson_find_n(const uint8_t *doc, size_t len, const char *key, size_t key_len, BsonValue *out) {
    BsonIter it;
    if (!bson_iter_init(&it, doc, len)) {
        return false;
    }
    while (bson_iter_next(&it)) {
        if (it.key_len == key_len && memcmp(it.key, key, key_len) == 0) {
            if (out != NULL) {
                *out = it.value;
            }
            return true;
        }
    }
    return false;
}

bool bson_find(const uint8_t *doc, size_t len, const char *key, BsonValue *out) {
    return bson_find_n(doc, len, key, strlen(key), out);
}

bool bson_value_find_path(const BsonValue *container, const char *path, size_t path_len, BsonValue *out) {
    BsonValue cur = *container;
    size_t pos = 0;
    for (;;) {
        if (cur.type != BSON_TYPE_DOCUMENT && cur.type != BSON_TYPE_ARRAY) {
            return false;
        }
        const char *dot = memchr(path + pos, '.', path_len - pos);
        size_t comp = dot != NULL ? (size_t)(dot - (path + pos)) : path_len - pos;
        BsonValue next;
        if (!bson_find_n(cur.v.doc.data, cur.v.doc.len, path + pos, comp, &next)) {
            return false;
        }
        if (dot == NULL) {
            if (out != NULL) {
                *out = next;
            }
            return true;
        }
        cur = next;
        pos += comp + 1;
    }
}

bool bson_find_path(const uint8_t *doc, size_t len, const char *path, BsonValue *out) {
    if (doc == NULL || len < 5) {
        return false;
    }
    BsonValue root = bson_document_value(doc, bson_declared_len(doc) <= len ? bson_declared_len(doc) : len,
                                         false);
    return bson_value_find_path(&root, path, strlen(path), out);
}

bool bson_is_empty(const uint8_t *doc, size_t len) {
    BsonIter it;
    if (!bson_iter_init(&it, doc, len)) {
        return true;
    }
    return !bson_iter_next(&it);
}

uint32_t bson_count_keys(const uint8_t *doc, size_t len) {
    BsonIter it;
    uint32_t n = 0;
    if (bson_iter_init(&it, doc, len)) {
        while (bson_iter_next(&it)) {
            n++;
        }
    }
    return n;
}

const char *bson_first_key(const uint8_t *doc, size_t len) {
    BsonIter it;
    if (!bson_iter_init(&it, doc, len) || !bson_iter_next(&it)) {
        return NULL;
    }
    return it.key;
}

/* ---- builder -------------------------------------------------------------- */

/* The root length placeholder is written lazily, so a builder that was just
 * finished (or reset) owns no memory until something is appended. */
static bool ensure_root(BsonBuilder *b) {
    if (b->buf.len == 0) {
        static const uint8_t zero[4] = {0, 0, 0, 0};
        if (!buf_append(&b->buf, zero, 4)) {
            b->error = NOSQLITE_ERR_OUT_OF_MEMORY;
            return false;
        }
    }
    return true;
}

static void start_root(BsonBuilder *b) {
    if (b->buf.oom) {
        buf_free(&b->buf);
    }
    b->buf.len = 0;
    b->error = NOSQLITE_OK;
    b->start[0] = 0;
    b->index[0] = 0;
    b->is_array[0] = 0;
    b->depth = 1;
}

void bson_builder_init_max(BsonBuilder *b, size_t max_size) {
    buf_init(&b->buf);
    b->max_size = max_size != 0 ? max_size : BSON_MAX_BUILD_SIZE;
    start_root(b);
}

void bson_builder_init(BsonBuilder *b) {
    bson_builder_init_max(b, 0);
}

void bson_builder_free(BsonBuilder *b) {
    buf_free(&b->buf);
    b->depth = 0;
    b->error = NOSQLITE_ERR_INVALID_ARGUMENT;
}

void bson_builder_reset(BsonBuilder *b) {
    start_root(b);
}

size_t bson_builder_size(const BsonBuilder *b) {
    size_t len = b->buf.len < 4 ? 4 : b->buf.len;
    return len + (size_t)(b->depth > 0 ? b->depth : 0);
}

/* Checks the size limit (open terminators included) and reserves memory. */
static bool ensure(BsonBuilder *b, size_t extra) {
    if (b->error != NOSQLITE_OK || !ensure_root(b)) {
        return false;
    }
    if (extra > b->max_size || b->buf.len + extra + (size_t)b->depth > b->max_size) {
        b->error = NOSQLITE_ERR_DOC_TOO_LARGE;
        return false;
    }
    if (!buf_reserve(&b->buf, extra + 1)) {
        b->error = NOSQLITE_ERR_OUT_OF_MEMORY;
        return false;
    }
    return true;
}

static void put_raw(BsonBuilder *b, const void *p, size_t n) {
    if (n > 0) {
        memcpy(b->buf.data + b->buf.len, p, n);
        b->buf.len += n;
    }
}

static void put_byte(BsonBuilder *b, uint8_t v) {
    b->buf.data[b->buf.len++] = v;
}

static void put32(BsonBuilder *b, uint32_t v) {
    put_u32(b->buf.data + b->buf.len, v);
    b->buf.len += 4;
}

static void put64(BsonBuilder *b, uint64_t v) {
    put_u64(b->buf.data + b->buf.len, v);
    b->buf.len += 8;
}

/* Writes type byte and key; reserves `payload` more bytes for the value. */
static bool begin_element(BsonBuilder *b, uint8_t type, const char *key, size_t key_len, size_t payload) {
    if (b->error != NOSQLITE_OK) {
        return false;
    }
    if (b->depth < 1) {
        b->error = NOSQLITE_ERR_INVALID_ARGUMENT;
        return false;
    }
    int lvl = b->depth - 1;
    char idx[16];
    if (b->is_array[lvl]) {
        int n = snprintf(idx, sizeof(idx), "%u", (unsigned)b->index[lvl]);
        key = idx;
        key_len = (size_t)n;
    } else if (key == NULL || (key_len > 0 && memchr(key, 0, key_len) != NULL)) {
        b->error = NOSQLITE_ERR_INVALID_ARGUMENT;
        return false;
    }
    if (payload > b->max_size || !ensure(b, 1 + key_len + 1 + payload)) {
        if (b->error == NOSQLITE_OK) {
            b->error = NOSQLITE_ERR_DOC_TOO_LARGE;
        }
        return false;
    }
    if (b->is_array[lvl]) {
        b->index[lvl]++;
    }
    put_byte(b, type);
    put_raw(b, key, key_len);
    put_byte(b, 0);
    return true;
}

static size_t key_length(const char *key) {
    return key != NULL ? strlen(key) : 0;
}

bool bson_append_value_n(BsonBuilder *b, const char *key, size_t key_len, const BsonValue *v) {
    if (v == NULL) {
        if (b->error == NOSQLITE_OK) {
            b->error = NOSQLITE_ERR_INVALID_ARGUMENT;
        }
        return false;
    }
    switch (v->type) {
        case BSON_TYPE_DOUBLE: {
            if (!begin_element(b, v->type, key, key_len, 8)) return false;
            uint64_t bits;
            memcpy(&bits, &v->v.dbl, sizeof(bits));
            put64(b, bits);
            return true;
        }
        case BSON_TYPE_STRING:
        case BSON_TYPE_CODE:
        case BSON_TYPE_SYMBOL: {
            size_t n = v->v.str.len;
            if (n >= INT32_MAX - 5) {
                b->error = NOSQLITE_ERR_DOC_TOO_LARGE;
                return false;
            }
            if (!begin_element(b, v->type, key, key_len, 4 + n + 1)) return false;
            put32(b, (uint32_t)n + 1);
            put_raw(b, v->v.str.data, n);
            put_byte(b, 0);
            return true;
        }
        case BSON_TYPE_DOCUMENT:
        case BSON_TYPE_ARRAY:
            if (v->v.doc.len < 5) {
                b->error = NOSQLITE_ERR_DOC_INVALID;
                return false;
            }
            if (!begin_element(b, v->type, key, key_len, v->v.doc.len)) return false;
            put_raw(b, v->v.doc.data, v->v.doc.len);
            return true;
        case BSON_TYPE_BINARY:
            if (v->v.bin.len >= INT32_MAX - 5) {
                b->error = NOSQLITE_ERR_DOC_TOO_LARGE;
                return false;
            }
            if (!begin_element(b, v->type, key, key_len, 5 + (size_t)v->v.bin.len)) return false;
            put32(b, v->v.bin.len);
            put_byte(b, v->v.bin.subtype);
            put_raw(b, v->v.bin.data, v->v.bin.len);
            return true;
        case BSON_TYPE_UNDEFINED:
        case BSON_TYPE_NULL:
        case BSON_TYPE_MINKEY:
        case BSON_TYPE_MAXKEY:
            return begin_element(b, v->type, key, key_len, 0);
        case BSON_TYPE_OID:
            if (!begin_element(b, v->type, key, key_len, BSON_OID_SIZE)) return false;
            put_raw(b, v->v.oid, BSON_OID_SIZE);
            return true;
        case BSON_TYPE_BOOL:
            if (!begin_element(b, v->type, key, key_len, 1)) return false;
            put_byte(b, v->v.boolean ? 1 : 0);
            return true;
        case BSON_TYPE_DATETIME:
        case BSON_TYPE_INT64:
            if (!begin_element(b, v->type, key, key_len, 8)) return false;
            put64(b, (uint64_t)v->v.i64);
            return true;
        case BSON_TYPE_REGEX: {
            const char *pat = v->v.regex.pattern != NULL ? v->v.regex.pattern : "";
            const char *opt = v->v.regex.options != NULL ? v->v.regex.options : "";
            size_t pn = strlen(pat), on = strlen(opt);
            if (!begin_element(b, v->type, key, key_len, pn + on + 2)) return false;
            put_raw(b, pat, pn + 1);
            put_raw(b, opt, on + 1);
            return true;
        }
        case BSON_TYPE_DBPOINTER: {
            size_t n = v->v.dbptr.ns_len;
            if (!begin_element(b, v->type, key, key_len, 4 + n + 1 + BSON_OID_SIZE)) return false;
            put32(b, (uint32_t)n + 1);
            put_raw(b, v->v.dbptr.ns, n);
            put_byte(b, 0);
            put_raw(b, v->v.dbptr.oid, BSON_OID_SIZE);
            return true;
        }
        case BSON_TYPE_CODEWSCOPE: {
            size_t cn = v->v.codews.code_len, sn = v->v.codews.scope_len;
            size_t total = 4 + 4 + cn + 1 + sn;
            if (sn < 5 || total >= INT32_MAX) {
                b->error = NOSQLITE_ERR_DOC_INVALID;
                return false;
            }
            if (!begin_element(b, v->type, key, key_len, total)) return false;
            put32(b, (uint32_t)total);
            put32(b, (uint32_t)cn + 1);
            put_raw(b, v->v.codews.code, cn);
            put_byte(b, 0);
            put_raw(b, v->v.codews.scope, sn);
            return true;
        }
        case BSON_TYPE_INT32:
            if (!begin_element(b, v->type, key, key_len, 4)) return false;
            put32(b, (uint32_t)v->v.i32);
            return true;
        case BSON_TYPE_TIMESTAMP:
            if (!begin_element(b, v->type, key, key_len, 8)) return false;
            put32(b, v->v.ts.increment);
            put32(b, v->v.ts.seconds);
            return true;
        case BSON_TYPE_DECIMAL128:
            if (!begin_element(b, v->type, key, key_len, BSON_DEC128_SIZE)) return false;
            put_raw(b, v->v.dec128, BSON_DEC128_SIZE);
            return true;
        default:
            if (b->error == NOSQLITE_OK) {
                b->error = NOSQLITE_ERR_INVALID_ARGUMENT;
            }
            return false;
    }
}

bool bson_append_value(BsonBuilder *b, const char *key, const BsonValue *v) {
    return bson_append_value_n(b, key, key_length(key), v);
}

bool bson_append_iter(BsonBuilder *b, const BsonIter *it) {
    return bson_append_value_n(b, it->key, it->key_len, &it->value);
}

bool bson_append_double(BsonBuilder *b, const char *key, double x) {
    BsonValue v = bson_double(x);
    return bson_append_value(b, key, &v);
}

bool bson_append_string(BsonBuilder *b, const char *key, const char *s) {
    if (s == NULL) {
        if (b->error == NOSQLITE_OK) b->error = NOSQLITE_ERR_INVALID_ARGUMENT;
        return false;
    }
    return bson_append_string_n(b, key, s, strlen(s));
}

bool bson_append_string_n(BsonBuilder *b, const char *key, const char *s, size_t len) {
    BsonValue v = bson_string_n(s, len);
    return bson_append_value(b, key, &v);
}

bool bson_append_document(BsonBuilder *b, const char *key, const uint8_t *doc, size_t len) {
    BsonValue v = bson_document_value(doc, len, false);
    return bson_append_value(b, key, &v);
}

bool bson_append_array(BsonBuilder *b, const char *key, const uint8_t *arr, size_t len) {
    BsonValue v = bson_document_value(arr, len, true);
    return bson_append_value(b, key, &v);
}

bool bson_append_binary(BsonBuilder *b, const char *key, uint8_t subtype, const void *data, size_t len) {
    BsonValue v;
    v.type = BSON_TYPE_BINARY;
    v.v.bin.subtype = subtype;
    v.v.bin.data = data;
    v.v.bin.len = (uint32_t)len;
    if (len >= INT32_MAX) {
        b->error = NOSQLITE_ERR_DOC_TOO_LARGE;
        return false;
    }
    return bson_append_value(b, key, &v);
}

static bool append_empty(BsonBuilder *b, const char *key, uint8_t type) {
    BsonValue v;
    v.type = type;
    v.v.i64 = 0;
    return bson_append_value(b, key, &v);
}

bool bson_append_undefined(BsonBuilder *b, const char *key) {
    return append_empty(b, key, BSON_TYPE_UNDEFINED);
}

bool bson_append_null(BsonBuilder *b, const char *key) {
    return append_empty(b, key, BSON_TYPE_NULL);
}

bool bson_append_minkey(BsonBuilder *b, const char *key) {
    return append_empty(b, key, BSON_TYPE_MINKEY);
}

bool bson_append_maxkey(BsonBuilder *b, const char *key) {
    return append_empty(b, key, BSON_TYPE_MAXKEY);
}

bool bson_append_oid(BsonBuilder *b, const char *key, const uint8_t oid[BSON_OID_SIZE]) {
    BsonValue v;
    v.type = BSON_TYPE_OID;
    memcpy(v.v.oid, oid, BSON_OID_SIZE);
    return bson_append_value(b, key, &v);
}

bool bson_append_bool(BsonBuilder *b, const char *key, bool x) {
    BsonValue v = bson_bool(x);
    return bson_append_value(b, key, &v);
}

bool bson_append_datetime(BsonBuilder *b, const char *key, int64_t ms) {
    BsonValue v;
    v.type = BSON_TYPE_DATETIME;
    v.v.datetime = ms;
    return bson_append_value(b, key, &v);
}

bool bson_append_regex(BsonBuilder *b, const char *key, const char *pattern, const char *options) {
    BsonValue v;
    v.type = BSON_TYPE_REGEX;
    v.v.regex.pattern = pattern;
    v.v.regex.options = options;
    return bson_append_value(b, key, &v);
}

bool bson_append_dbpointer(BsonBuilder *b, const char *key, const char *ns, const uint8_t oid[BSON_OID_SIZE]) {
    BsonValue v;
    v.type = BSON_TYPE_DBPOINTER;
    v.v.dbptr.ns = ns;
    v.v.dbptr.ns_len = (uint32_t)strlen(ns);
    memcpy(v.v.dbptr.oid, oid, BSON_OID_SIZE);
    return bson_append_value(b, key, &v);
}

bool bson_append_code(BsonBuilder *b, const char *key, const char *code) {
    BsonValue v = bson_string(code);
    v.type = BSON_TYPE_CODE;
    return bson_append_value(b, key, &v);
}

bool bson_append_symbol(BsonBuilder *b, const char *key, const char *symbol) {
    BsonValue v = bson_string(symbol);
    v.type = BSON_TYPE_SYMBOL;
    return bson_append_value(b, key, &v);
}

bool bson_append_codewscope(BsonBuilder *b, const char *key, const char *code, const uint8_t *scope,
                            size_t scope_len) {
    BsonValue v;
    v.type = BSON_TYPE_CODEWSCOPE;
    v.v.codews.code = code;
    v.v.codews.code_len = (uint32_t)strlen(code);
    v.v.codews.scope = scope;
    v.v.codews.scope_len = (uint32_t)scope_len;
    return bson_append_value(b, key, &v);
}

bool bson_append_int32(BsonBuilder *b, const char *key, int32_t x) {
    BsonValue v = bson_int32(x);
    return bson_append_value(b, key, &v);
}

bool bson_append_timestamp(BsonBuilder *b, const char *key, uint32_t seconds, uint32_t increment) {
    BsonValue v;
    v.type = BSON_TYPE_TIMESTAMP;
    v.v.ts.seconds = seconds;
    v.v.ts.increment = increment;
    return bson_append_value(b, key, &v);
}

bool bson_append_int64(BsonBuilder *b, const char *key, int64_t x) {
    BsonValue v = bson_int64(x);
    return bson_append_value(b, key, &v);
}

bool bson_append_decimal128(BsonBuilder *b, const char *key, const uint8_t d[BSON_DEC128_SIZE]) {
    BsonValue v;
    v.type = BSON_TYPE_DECIMAL128;
    memcpy(v.v.dec128, d, BSON_DEC128_SIZE);
    return bson_append_value(b, key, &v);
}

static bool begin_level(BsonBuilder *b, uint8_t type, const char *key, size_t key_len) {
    if (b->error != NOSQLITE_OK) {
        return false;
    }
    if (b->depth >= BSON_MAX_DEPTH) {
        b->error = NOSQLITE_ERR_DOC_INVALID;
        return false;
    }
    if (!begin_element(b, type, key, key_len, 5)) {
        return false;
    }
    int lvl = b->depth;
    b->start[lvl] = (uint32_t)b->buf.len;
    put32(b, 0);
    b->index[lvl] = 0;
    b->is_array[lvl] = type == BSON_TYPE_ARRAY;
    b->depth++;
    return true;
}

bool bson_begin_document(BsonBuilder *b, const char *key) {
    return begin_level(b, BSON_TYPE_DOCUMENT, key, key_length(key));
}

bool bson_begin_document_n(BsonBuilder *b, const char *key, size_t key_len) {
    return begin_level(b, BSON_TYPE_DOCUMENT, key, key_len);
}

bool bson_begin_array(BsonBuilder *b, const char *key) {
    return begin_level(b, BSON_TYPE_ARRAY, key, key_length(key));
}

bool bson_begin_array_n(BsonBuilder *b, const char *key, size_t key_len) {
    return begin_level(b, BSON_TYPE_ARRAY, key, key_len);
}

bool bson_end(BsonBuilder *b) {
    if (b->error != NOSQLITE_OK) {
        return false;
    }
    if (b->depth <= 1) {
        b->error = NOSQLITE_ERR_INVALID_ARGUMENT;
        return false;
    }
    if (!buf_putc(&b->buf, 0)) {
        b->error = NOSQLITE_ERR_OUT_OF_MEMORY;
        return false;
    }
    uint32_t start = b->start[b->depth - 1];
    put_u32(b->buf.data + start, (uint32_t)(b->buf.len - start));
    b->depth--;
    return true;
}

int bson_builder_finish(BsonBuilder *b, BsonDoc *out) {
    int rc = b->error;
    if (rc == NOSQLITE_OK && b->depth != 1) {
        rc = NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    if (rc == NOSQLITE_OK && !ensure_root(b)) {
        rc = NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    if (rc == NOSQLITE_OK && !buf_putc(&b->buf, 0)) {
        rc = NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    if (rc == NOSQLITE_OK && b->buf.len > b->max_size) {
        rc = NOSQLITE_ERR_DOC_TOO_LARGE;
    }
    if (rc != NOSQLITE_OK) {
        start_root(b);
        return rc;
    }
    put_u32(b->buf.data, (uint32_t)b->buf.len);
    size_t len = 0;
    uint8_t *data = buf_detach(&b->buf, &len);
    if (data == NULL) {
        start_root(b);
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    out->data = data;
    out->len = len;
    start_root(b);
    return NOSQLITE_OK;
}

uint32_t bson_builder_mark(BsonBuilder *b) {
    ensure_root(b);
    return (uint32_t)b->buf.len;
}

void bson_builder_rollback(BsonBuilder *b, uint32_t mark) {
    if (b->depth < 1 || mark > b->buf.len || mark < b->start[b->depth - 1] + 4) {
        return;
    }
    b->buf.len = mark;
    int lvl = b->depth - 1;
    if (b->is_array[lvl] && b->index[lvl] > 0) {
        b->index[lvl]--;
    }
}
