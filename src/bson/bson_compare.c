#include <math.h>
#include <string.h>

#include "../core/util/bytes.h"
#include "bson.h"

/* ---- numbers ------------------------------------------------------------- */

bool bson_is_number(const BsonValue *v) {
    return v->type == BSON_TYPE_INT32 || v->type == BSON_TYPE_INT64 || v->type == BSON_TYPE_DOUBLE ||
           v->type == BSON_TYPE_DECIMAL128;
}

double bson_as_double(const BsonValue *v) {
    switch (v->type) {
        case BSON_TYPE_INT32: return (double)v->v.i32;
        case BSON_TYPE_INT64: return (double)v->v.i64;
        case BSON_TYPE_DOUBLE: return v->v.dbl;
        case BSON_TYPE_DECIMAL128: return bson_dec128_to_double(v->v.dec128);
        default: return 0.0;
    }
}

#define TWO_63 9223372036854775808.0

bool bson_as_int64(const BsonValue *v, int64_t *out) {
    switch (v->type) {
        case BSON_TYPE_INT32:
            *out = v->v.i32;
            return true;
        case BSON_TYPE_INT64:
            *out = v->v.i64;
            return true;
        case BSON_TYPE_DOUBLE:
        case BSON_TYPE_DECIMAL128: {
            double d = bson_as_double(v);
            if (isnan(d) || d < -TWO_63 || d >= TWO_63 || floor(d) != d) {
                return false;
            }
            *out = (int64_t)d;
            return true;
        }
        default:
            return false;
    }
}

bool bson_is_truthy(const BsonValue *v) {
    switch (v->type) {
        case BSON_TYPE_BOOL: return v->v.boolean;
        case BSON_TYPE_NULL:
        case BSON_TYPE_UNDEFINED: return false;
        case BSON_TYPE_INT32: return v->v.i32 != 0;
        case BSON_TYPE_INT64: return v->v.i64 != 0;
        case BSON_TYPE_DOUBLE: return v->v.dbl != 0.0;
        case BSON_TYPE_DECIMAL128: return bson_dec128_to_double(v->v.dec128) != 0.0;
        default: return true;
    }
}

/* ---- type order ---------------------------------------------------------- */

int bson_type_rank(uint8_t type) {
    switch (type) {
        case BSON_TYPE_MINKEY: return -1;
        case BSON_TYPE_EOD:
        case BSON_TYPE_UNDEFINED: return 0;
        case BSON_TYPE_NULL: return 5;
        case BSON_TYPE_DOUBLE:
        case BSON_TYPE_INT32:
        case BSON_TYPE_INT64:
        case BSON_TYPE_DECIMAL128: return 10;
        case BSON_TYPE_STRING:
        case BSON_TYPE_SYMBOL: return 15;
        case BSON_TYPE_DOCUMENT: return 20;
        case BSON_TYPE_ARRAY: return 25;
        case BSON_TYPE_BINARY: return 30;
        case BSON_TYPE_OID: return 35;
        case BSON_TYPE_BOOL: return 40;
        case BSON_TYPE_DATETIME: return 45;
        case BSON_TYPE_TIMESTAMP: return 47;
        case BSON_TYPE_REGEX: return 50;
        case BSON_TYPE_DBPOINTER: return 55;
        case BSON_TYPE_CODE: return 60;
        case BSON_TYPE_CODEWSCOPE: return 65;
        case BSON_TYPE_MAXKEY: return 127;
        default: return 126;
    }
}

static int cmp_int(int64_t a, int64_t b) {
    return a < b ? -1 : (a > b ? 1 : 0);
}

/* NaN sorts below every other number and equals itself (MongoDB rule). */
static int cmp_double(double a, double b) {
    if (isnan(a)) {
        return isnan(b) ? 0 : -1;
    }
    if (isnan(b)) {
        return 1;
    }
    return a < b ? -1 : (a > b ? 1 : 0);
}

/* Exact comparison: a double cannot represent every int64. */
static int cmp_int_double(int64_t a, double b) {
    if (isnan(b)) {
        return 1;
    }
    if (b >= TWO_63) {
        return -1;
    }
    if (b < -TWO_63) {
        return 1;
    }
    double fb = floor(b);
    int64_t ib = (int64_t)fb;
    if (a != ib) {
        return a < ib ? -1 : 1;
    }
    return fb < b ? -1 : 0;
}

static int cmp_numbers(const BsonValue *a, const BsonValue *b) {
    bool ai = a->type == BSON_TYPE_INT32 || a->type == BSON_TYPE_INT64;
    bool bi = b->type == BSON_TYPE_INT32 || b->type == BSON_TYPE_INT64;
    int64_t x, y;
    if (ai && bi) {
        x = a->type == BSON_TYPE_INT32 ? a->v.i32 : a->v.i64;
        y = b->type == BSON_TYPE_INT32 ? b->v.i32 : b->v.i64;
        return cmp_int(x, y);
    }
    if (ai) {
        x = a->type == BSON_TYPE_INT32 ? a->v.i32 : a->v.i64;
        return cmp_int_double(x, bson_as_double(b));
    }
    if (bi) {
        y = b->type == BSON_TYPE_INT32 ? b->v.i32 : b->v.i64;
        return -cmp_int_double(y, bson_as_double(a));
    }
    return cmp_double(bson_as_double(a), bson_as_double(b));
}

static int cmp_bytes(const void *a, size_t alen, const void *b, size_t blen) {
    size_t n = alen < blen ? alen : blen;
    int c = n > 0 ? memcmp(a, b, n) : 0;
    if (c != 0) {
        return c < 0 ? -1 : 1;
    }
    return alen < blen ? -1 : (alen > blen ? 1 : 0);
}

int bson_compare_docs(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen) {
    BsonIter ia, ib;
    bool oka = bson_iter_init(&ia, a, alen);
    bool okb = bson_iter_init(&ib, b, blen);
    if (!oka || !okb) {
        return oka == okb ? 0 : (oka ? 1 : -1);
    }
    for (;;) {
        bool ha = bson_iter_next(&ia);
        bool hb = bson_iter_next(&ib);
        if (!ha || !hb) {
            return ha == hb ? 0 : (ha ? 1 : -1);
        }
        int ra = bson_type_rank(ia.value.type), rb = bson_type_rank(ib.value.type);
        if (ra != rb) {
            return ra < rb ? -1 : 1;
        }
        int c = cmp_bytes(ia.key, ia.key_len, ib.key, ib.key_len);
        if (c != 0) {
            return c;
        }
        c = bson_compare(&ia.value, &ib.value);
        if (c != 0) {
            return c;
        }
    }
}

int bson_compare(const BsonValue *a, const BsonValue *b) {
    int ra = bson_type_rank(a->type), rb = bson_type_rank(b->type);
    if (ra != rb) {
        return ra < rb ? -1 : 1;
    }
    switch (a->type) {
        case BSON_TYPE_MINKEY:
        case BSON_TYPE_MAXKEY:
        case BSON_TYPE_NULL:
        case BSON_TYPE_UNDEFINED:
        case BSON_TYPE_EOD:
            return 0;
        case BSON_TYPE_DOUBLE:
        case BSON_TYPE_INT32:
        case BSON_TYPE_INT64:
        case BSON_TYPE_DECIMAL128:
            return cmp_numbers(a, b);
        case BSON_TYPE_STRING:
        case BSON_TYPE_SYMBOL:
        case BSON_TYPE_CODE:
            return cmp_bytes(a->v.str.data, a->v.str.len, b->v.str.data, b->v.str.len);
        case BSON_TYPE_DOCUMENT:
        case BSON_TYPE_ARRAY:
            return bson_compare_docs(a->v.doc.data, a->v.doc.len, b->v.doc.data, b->v.doc.len);
        case BSON_TYPE_BINARY:
            if (a->v.bin.len != b->v.bin.len) {
                return a->v.bin.len < b->v.bin.len ? -1 : 1;
            }
            if (a->v.bin.subtype != b->v.bin.subtype) {
                return a->v.bin.subtype < b->v.bin.subtype ? -1 : 1;
            }
            return cmp_bytes(a->v.bin.data, a->v.bin.len, b->v.bin.data, b->v.bin.len);
        case BSON_TYPE_OID:
            return cmp_bytes(a->v.oid, BSON_OID_SIZE, b->v.oid, BSON_OID_SIZE);
        case BSON_TYPE_BOOL:
            return (int)a->v.boolean - (int)b->v.boolean;
        case BSON_TYPE_DATETIME:
            return cmp_int(a->v.datetime, b->v.datetime);
        case BSON_TYPE_TIMESTAMP: {
            uint64_t x = ((uint64_t)a->v.ts.seconds << 32) | a->v.ts.increment;
            uint64_t y = ((uint64_t)b->v.ts.seconds << 32) | b->v.ts.increment;
            return x < y ? -1 : (x > y ? 1 : 0);
        }
        case BSON_TYPE_REGEX: {
            int c = strcmp(a->v.regex.pattern, b->v.regex.pattern);
            if (c == 0) {
                c = strcmp(a->v.regex.options, b->v.regex.options);
            }
            return c < 0 ? -1 : (c > 0 ? 1 : 0);
        }
        case BSON_TYPE_DBPOINTER: {
            if (a->v.dbptr.ns_len != b->v.dbptr.ns_len) {
                return a->v.dbptr.ns_len < b->v.dbptr.ns_len ? -1 : 1;
            }
            int c = cmp_bytes(a->v.dbptr.ns, a->v.dbptr.ns_len, b->v.dbptr.ns, b->v.dbptr.ns_len);
            return c != 0 ? c : cmp_bytes(a->v.dbptr.oid, BSON_OID_SIZE, b->v.dbptr.oid, BSON_OID_SIZE);
        }
        case BSON_TYPE_CODEWSCOPE: {
            int c = cmp_bytes(a->v.codews.code, a->v.codews.code_len, b->v.codews.code, b->v.codews.code_len);
            return c != 0 ? c
                          : bson_compare_docs(a->v.codews.scope, a->v.codews.scope_len, b->v.codews.scope,
                                              b->v.codews.scope_len);
        }
        default:
            return 0;
    }
}

/* ---- canonical keys ------------------------------------------------------- */

static bool key_u32(Buf *out, uint32_t v) {
    uint8_t b[4];
    put_u32(b, v);
    return buf_append(out, b, 4);
}

static bool key_u64(Buf *out, uint64_t v) {
    uint8_t b[8];
    put_u64(b, v);
    return buf_append(out, b, 8);
}

static bool key_bytes(Buf *out, const void *p, size_t n) {
    return key_u32(out, (uint32_t)n) && buf_append(out, p, n);
}

static bool key_doc(Buf *out, const uint8_t *data, uint32_t len, bool with_keys) {
    BsonIter it;
    if (!bson_iter_init(&it, data, len)) {
        return buf_putc(out, 0);
    }
    while (bson_iter_next(&it)) {
        buf_putc(out, 1);
        if (with_keys) {
            key_bytes(out, it.key, it.key_len);
        }
        if (!bson_key_append(out, &it.value)) {
            return false;
        }
    }
    return buf_putc(out, 0);
}

bool bson_key_append(Buf *out, const BsonValue *v) {
    switch (v->type) {
        case BSON_TYPE_MINKEY: return buf_putc(out, 0x01);
        case BSON_TYPE_UNDEFINED: return buf_putc(out, 0x02);
        case BSON_TYPE_NULL: return buf_putc(out, 0x05);
        case BSON_TYPE_INT32:
        case BSON_TYPE_INT64:
        case BSON_TYPE_DOUBLE: {
            int64_t i;
            if (bson_as_int64(v, &i)) {
                return buf_putc(out, 0x11) && key_u64(out, (uint64_t)i);
            }
            double d = v->v.dbl;
            if (isnan(d)) {
                return buf_putc(out, 0x10);
            }
            uint64_t bits;
            memcpy(&bits, &d, sizeof(bits));
            return buf_putc(out, 0x12) && key_u64(out, bits);
        }
        case BSON_TYPE_DECIMAL128:
            if (bson_dec128_is_nan(v->v.dec128)) {
                return buf_putc(out, 0x10);
            }
            return buf_putc(out, 0x13) && buf_append(out, v->v.dec128, BSON_DEC128_SIZE);
        case BSON_TYPE_STRING:
        case BSON_TYPE_SYMBOL:
            return buf_putc(out, 0x20) && key_bytes(out, v->v.str.data, v->v.str.len);
        case BSON_TYPE_DOCUMENT:
            return buf_putc(out, 0x30) && key_doc(out, v->v.doc.data, v->v.doc.len, true);
        case BSON_TYPE_ARRAY:
            return buf_putc(out, 0x40) && key_doc(out, v->v.doc.data, v->v.doc.len, false);
        case BSON_TYPE_BINARY:
            return buf_putc(out, 0x50) && buf_putc(out, (char)v->v.bin.subtype) &&
                   key_bytes(out, v->v.bin.data, v->v.bin.len);
        case BSON_TYPE_OID:
            return buf_putc(out, 0x60) && buf_append(out, v->v.oid, BSON_OID_SIZE);
        case BSON_TYPE_BOOL:
            return buf_putc(out, 0x70) && buf_putc(out, v->v.boolean ? 1 : 0);
        case BSON_TYPE_DATETIME:
            return buf_putc(out, (char)0x80) && key_u64(out, (uint64_t)v->v.datetime);
        case BSON_TYPE_TIMESTAMP:
            return buf_putc(out, (char)0x88) && key_u32(out, v->v.ts.seconds) && key_u32(out, v->v.ts.increment);
        case BSON_TYPE_REGEX:
            return buf_putc(out, (char)0x90) && key_bytes(out, v->v.regex.pattern, strlen(v->v.regex.pattern)) &&
                   key_bytes(out, v->v.regex.options, strlen(v->v.regex.options));
        case BSON_TYPE_DBPOINTER:
            return buf_putc(out, (char)0x98) && key_bytes(out, v->v.dbptr.ns, v->v.dbptr.ns_len) &&
                   buf_append(out, v->v.dbptr.oid, BSON_OID_SIZE);
        case BSON_TYPE_CODE:
            return buf_putc(out, (char)0xA0) && key_bytes(out, v->v.str.data, v->v.str.len);
        case BSON_TYPE_CODEWSCOPE:
            return buf_putc(out, (char)0xA8) && key_bytes(out, v->v.codews.code, v->v.codews.code_len) &&
                   key_doc(out, v->v.codews.scope, v->v.codews.scope_len, true);
        case BSON_TYPE_MAXKEY:
            return buf_putc(out, (char)0xFF);
        default:
            return buf_putc(out, (char)0xFE);
    }
}

uint64_t bson_hash(const void *data, size_t len) {
    const uint8_t *p = data;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}
