#include "document.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../../errors/storage_error.h"
#include "../util/bytes.h"

#define DOC_MIN_SIZE 5u /* int32 size + terminator */

/* ---- Builder ---------------------------------------------------------- */

void doc_builder_init(DocBuilder *b) {
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
    b->error = NOSQLITE_OK;
    b->buf = malloc(64);
    if (b->buf == NULL) {
        b->error = NOSQLITE_ERR_OUT_OF_MEMORY;
        return;
    }
    b->cap = 64;
    memset(b->buf, 0, 4); /* size placeholder */
    b->len = 4;
}

void doc_builder_free(DocBuilder *b) {
    free(b->buf);
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
}

static int builder_reserve(DocBuilder *b, size_t extra) {
    if (b->error != NOSQLITE_OK) {
        return b->error;
    }
    if (b->len + extra + 1 <= b->cap) { /* +1 keeps room for the terminator */
        return NOSQLITE_OK;
    }
    size_t cap = b->cap ? b->cap : 64;
    while (cap < b->len + extra + 1) {
        if (cap > SIZE_MAX / 2) {
            b->error = NOSQLITE_ERR_OUT_OF_MEMORY;
            return b->error;
        }
        cap *= 2;
    }
    uint8_t *grown = realloc(b->buf, cap);
    if (grown == NULL) {
        b->error = NOSQLITE_ERR_OUT_OF_MEMORY;
        return b->error;
    }
    b->buf = grown;
    b->cap = cap;
    return NOSQLITE_OK;
}

/* Appends type byte + key; payload must be reserved by the caller afterwards. */
static int builder_begin(DocBuilder *b, DocType type, const char *key, size_t payload) {
    if (b->error != NOSQLITE_OK) {
        return b->error;
    }
    if (key == NULL || key[0] == '\0' || strlen(key) > DOC_MAX_KEY_LEN) {
        b->error = NOSQLITE_ERR_INVALID_ARGUMENT;
        return b->error;
    }
    size_t klen = strlen(key) + 1;
    if (builder_reserve(b, 1 + klen + payload) != NOSQLITE_OK) {
        return b->error;
    }
    b->buf[b->len++] = (uint8_t)type;
    memcpy(b->buf + b->len, key, klen);
    b->len += klen;
    return NOSQLITE_OK;
}

int doc_builder_add_null(DocBuilder *b, const char *key) {
    return builder_begin(b, DOC_NULL, key, 0);
}

int doc_builder_add_bool(DocBuilder *b, const char *key, bool value) {
    int rc = builder_begin(b, DOC_BOOL, key, 1);
    if (rc == NOSQLITE_OK) {
        b->buf[b->len++] = value ? 1 : 0;
    }
    return rc;
}

int doc_builder_add_int32(DocBuilder *b, const char *key, int32_t value) {
    int rc = builder_begin(b, DOC_INT32, key, 4);
    if (rc == NOSQLITE_OK) {
        put_u32(b->buf + b->len, (uint32_t)value);
        b->len += 4;
    }
    return rc;
}

int doc_builder_add_int64(DocBuilder *b, const char *key, int64_t value) {
    int rc = builder_begin(b, DOC_INT64, key, 8);
    if (rc == NOSQLITE_OK) {
        put_u64(b->buf + b->len, (uint64_t)value);
        b->len += 8;
    }
    return rc;
}

int doc_builder_add_double(DocBuilder *b, const char *key, double value) {
    int rc = builder_begin(b, DOC_DOUBLE, key, 8);
    if (rc == NOSQLITE_OK) {
        uint64_t bits;
        memcpy(&bits, &value, sizeof(bits));
        put_u64(b->buf + b->len, bits);
        b->len += 8;
    }
    return rc;
}

int doc_builder_add_string(DocBuilder *b, const char *key, const char *value) {
    if (value == NULL) {
        if (b->error == NOSQLITE_OK) {
            b->error = NOSQLITE_ERR_INVALID_ARGUMENT;
        }
        return b->error;
    }
    size_t n = strlen(value) + 1;
    if (n > UINT32_MAX) {
        b->error = NOSQLITE_ERR_DOC_TOO_LARGE;
        return b->error;
    }
    int rc = builder_begin(b, DOC_STRING, key, 4 + n);
    if (rc == NOSQLITE_OK) {
        put_u32(b->buf + b->len, (uint32_t)n);
        b->len += 4;
        memcpy(b->buf + b->len, value, n);
        b->len += n;
    }
    return rc;
}

int doc_builder_add_uuid(DocBuilder *b, const char *key, const Uuid *value) {
    if (value == NULL) {
        if (b->error == NOSQLITE_OK) {
            b->error = NOSQLITE_ERR_INVALID_ARGUMENT;
        }
        return b->error;
    }
    int rc = builder_begin(b, DOC_UUID, key, UUID_SIZE);
    if (rc == NOSQLITE_OK) {
        memcpy(b->buf + b->len, value->bytes, UUID_SIZE);
        b->len += UUID_SIZE;
    }
    return rc;
}

int doc_builder_finish(DocBuilder *b, uint8_t **out_data, size_t *out_len) {
    if (out_data == NULL || out_len == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    if (b->error != NOSQLITE_OK) {
        return b->error;
    }
    if (b->len + 1 > UINT32_MAX) {
        return NOSQLITE_ERR_DOC_TOO_LARGE;
    }
    b->buf[b->len++] = 0;
    put_u32(b->buf, (uint32_t)b->len);

    *out_data = b->buf;
    *out_len = b->len;
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
    b->error = NOSQLITE_ERR_INVALID_ARGUMENT; /* builder consumed */
    return NOSQLITE_OK;
}

/* ---- Reading ---------------------------------------------------------- */

int doc_iter_init(DocIter *it, const uint8_t *data, size_t len) {
    if (it == NULL || data == NULL || len < DOC_MIN_SIZE || len > UINT32_MAX ||
        get_u32(data) != len || data[len - 1] != 0) {
        return NOSQLITE_ERR_DOC_INVALID;
    }
    it->data = data;
    it->len = len;
    it->pos = 4;
    return NOSQLITE_OK;
}

int doc_iter_next(DocIter *it, const char **key, DocValue *value) {
    const int bad = -NOSQLITE_ERR_DOC_INVALID;
    size_t end = it->len - 1; /* position of the terminator */

    if (it->pos == end) {
        return 0;
    }
    if (it->pos > end) {
        return bad;
    }

    uint8_t type = it->data[it->pos];
    if (type == 0) {
        return bad; /* terminator before the declared end */
    }

    size_t kstart = it->pos + 1;
    size_t kend = kstart;
    while (kend < end && it->data[kend] != 0) {
        kend++;
    }
    if (kend >= end || kend == kstart || kend - kstart > DOC_MAX_KEY_LEN) {
        return bad;
    }
    size_t vpos = kend + 1;
    size_t avail = end - vpos;

    DocValue v;
    memset(&v, 0, sizeof(v));
    v.type = (DocType)type;
    size_t vsize;

    switch (type) {
        case DOC_NULL:
            vsize = 0;
            break;
        case DOC_BOOL:
            if (avail < 1 || it->data[vpos] > 1) return bad;
            v.as.boolean = it->data[vpos] == 1;
            vsize = 1;
            break;
        case DOC_INT32:
            if (avail < 4) return bad;
            v.as.i32 = (int32_t)get_u32(it->data + vpos);
            vsize = 4;
            break;
        case DOC_INT64:
            if (avail < 8) return bad;
            v.as.i64 = (int64_t)get_u64(it->data + vpos);
            vsize = 8;
            break;
        case DOC_DOUBLE: {
            if (avail < 8) return bad;
            uint64_t bits = get_u64(it->data + vpos);
            memcpy(&v.as.dbl, &bits, sizeof(bits));
            vsize = 8;
            break;
        }
        case DOC_STRING: {
            if (avail < 4) return bad;
            uint32_t n = get_u32(it->data + vpos);
            if (n == 0 || (size_t)n > avail - 4 || it->data[vpos + 4 + n - 1] != 0) {
                return bad;
            }
            v.as.str.data = (const char *)(it->data + vpos + 4);
            v.as.str.length = n - 1;
            vsize = 4 + (size_t)n;
            break;
        }
        case DOC_UUID:
            if (avail < UUID_SIZE) return bad;
            memcpy(v.as.uuid.bytes, it->data + vpos, UUID_SIZE);
            vsize = UUID_SIZE;
            break;
        default:
            return bad;
    }

    if (key != NULL) {
        *key = (const char *)(it->data + kstart);
    }
    if (value != NULL) {
        *value = v;
    }
    it->pos = vpos + vsize;
    return 1;
}

int doc_validate(const uint8_t *data, size_t len) {
    DocIter it;
    int rc = doc_iter_init(&it, data, len);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    int n;
    while ((n = doc_iter_next(&it, NULL, NULL)) > 0) {
    }
    return n == 0 ? NOSQLITE_OK : NOSQLITE_ERR_DOC_INVALID;
}

int doc_get(const uint8_t *data, size_t len, const char *key, DocValue *out) {
    if (key == NULL || out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    DocIter it;
    int rc = doc_iter_init(&it, data, len);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    const char *k;
    DocValue v;
    int n;
    while ((n = doc_iter_next(&it, &k, &v)) > 0) {
        if (strcmp(k, key) == 0) {
            *out = v;
            return NOSQLITE_OK;
        }
    }
    return n == 0 ? NOSQLITE_ERR_NOT_FOUND : NOSQLITE_ERR_DOC_INVALID;
}

int doc_get_id(const uint8_t *data, size_t len, Uuid *out) {
    DocValue v;
    int rc = doc_get(data, len, DOC_ID_KEY, &v);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (v.type != DOC_UUID) {
        return NOSQLITE_ERR_DOC_INVALID;
    }
    *out = v.as.uuid;
    return NOSQLITE_OK;
}

int doc_ensure_id(const uint8_t *data, size_t len, uint8_t **out_data, size_t *out_len, Uuid *out_id) {
    if (out_data == NULL || out_len == NULL || out_id == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    int rc = doc_validate(data, len);
    if (rc != NOSQLITE_OK) {
        return rc;
    }

    rc = doc_get_id(data, len, out_id);
    if (rc == NOSQLITE_OK) {
        uint8_t *copy = malloc(len);
        if (copy == NULL) {
            return NOSQLITE_ERR_OUT_OF_MEMORY;
        }
        memcpy(copy, data, len);
        *out_data = copy;
        *out_len = len;
        return NOSQLITE_OK;
    }
    if (rc != NOSQLITE_ERR_NOT_FOUND) {
        return rc;
    }

    rc = uuid_generate(out_id);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    const size_t id_elem = 1 + sizeof(DOC_ID_KEY) + UUID_SIZE; /* type + "_id\0" + uuid */
    size_t total = len + id_elem;
    if (total > UINT32_MAX) {
        return NOSQLITE_ERR_DOC_TOO_LARGE;
    }
    uint8_t *buf = malloc(total);
    if (buf == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    put_u32(buf, (uint32_t)total);
    size_t pos = 4;
    buf[pos++] = DOC_UUID;
    memcpy(buf + pos, DOC_ID_KEY, sizeof(DOC_ID_KEY));
    pos += sizeof(DOC_ID_KEY);
    memcpy(buf + pos, out_id->bytes, UUID_SIZE);
    pos += UUID_SIZE;
    memcpy(buf + pos, data + 4, len - 4); /* original elements + terminator */

    *out_data = buf;
    *out_len = total;
    return NOSQLITE_OK;
}

static void print_json_string(FILE *out, const char *s, uint32_t len) {
    fputc('"', out);
    for (uint32_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  fputs("\\\"", out); break;
            case '\\': fputs("\\\\", out); break;
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            case '\t': fputs("\\t", out); break;
            default:
                if (c < 0x20) {
                    fprintf(out, "\\u%04x", c);
                } else {
                    fputc(c, out);
                }
        }
    }
    fputc('"', out);
}

void doc_print(FILE *out, const uint8_t *data, size_t len) {
    DocIter it;
    if (doc_iter_init(&it, data, len) != NOSQLITE_OK) {
        fputs("<invalid document>", out);
        return;
    }
    fputc('{', out);
    const char *key;
    DocValue v;
    int n;
    int first = 1;
    while ((n = doc_iter_next(&it, &key, &v)) > 0) {
        fputs(first ? " " : ", ", out);
        first = 0;
        print_json_string(out, key, (uint32_t)strlen(key));
        fputs(": ", out);
        switch (v.type) {
            case DOC_NULL:   fputs("null", out); break;
            case DOC_BOOL:   fputs(v.as.boolean ? "true" : "false", out); break;
            case DOC_INT32:  fprintf(out, "%d", (int)v.as.i32); break;
            case DOC_INT64:  fprintf(out, "%lld", (long long)v.as.i64); break;
            case DOC_DOUBLE:
                if (isfinite(v.as.dbl)) {
                    fprintf(out, "%.15g", v.as.dbl);
                } else {
                    fputs("null", out);
                }
                break;
            case DOC_STRING: print_json_string(out, v.as.str.data, v.as.str.length); break;
            case DOC_UUID: {
                char text[UUID_STRING_SIZE];
                uuid_to_string(&v.as.uuid, text);
                fprintf(out, "\"%s\"", text);
                break;
            }
        }
    }
    if (n < 0) {
        fputs(first ? " <invalid document>" : ", <invalid document>", out);
    }
    fputs(first ? "}" : " }", out);
}
