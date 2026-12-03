#ifndef NOSQLITE_BSON_H
#define NOSQLITE_BSON_H

/*
 * BSON (https://bsonspec.org/spec.html): reading, validation, building,
 * comparison in MongoDB order, canonical keys, ObjectId and Decimal128.
 *
 * Reading is zero-copy: BsonValue points into the buffer it was read from,
 * so the buffer must outlive the value. Every reader checks bounds, so a
 * malformed buffer never causes an out-of-bounds read; bson_validate() does
 * the full recursive check once at the trust boundary.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../core/util/buf.h"

#define BSON_MAX_DOC_SIZE (16 * 1024 * 1024)   /* maxBsonObjectSize for stored documents */
#define BSON_MAX_BUILD_SIZE (64 * 1024 * 1024) /* hard limit for commands and replies */
#define BSON_MAX_DEPTH 100                     /* nesting levels, the root included */
#define BSON_OID_SIZE 12
#define BSON_DEC128_SIZE 16
#define BSON_DEC128_STRING 48 /* buffer size for bson_dec128_to_string */

typedef enum BsonType {
    BSON_TYPE_EOD = 0x00,
    BSON_TYPE_DOUBLE = 0x01,
    BSON_TYPE_STRING = 0x02,
    BSON_TYPE_DOCUMENT = 0x03,
    BSON_TYPE_ARRAY = 0x04,
    BSON_TYPE_BINARY = 0x05,
    BSON_TYPE_UNDEFINED = 0x06, /* deprecated */
    BSON_TYPE_OID = 0x07,
    BSON_TYPE_BOOL = 0x08,
    BSON_TYPE_DATETIME = 0x09,
    BSON_TYPE_NULL = 0x0A,
    BSON_TYPE_REGEX = 0x0B,
    BSON_TYPE_DBPOINTER = 0x0C, /* deprecated */
    BSON_TYPE_CODE = 0x0D,
    BSON_TYPE_SYMBOL = 0x0E,     /* deprecated */
    BSON_TYPE_CODEWSCOPE = 0x0F, /* deprecated */
    BSON_TYPE_INT32 = 0x10,
    BSON_TYPE_TIMESTAMP = 0x11,
    BSON_TYPE_INT64 = 0x12,
    BSON_TYPE_DECIMAL128 = 0x13,
    BSON_TYPE_MINKEY = 0xFF,
    BSON_TYPE_MAXKEY = 0x7F
} BsonType;

#define BSON_SUBTYPE_GENERIC 0x00
#define BSON_SUBTYPE_FUNCTION 0x01
#define BSON_SUBTYPE_BINARY_OLD 0x02
#define BSON_SUBTYPE_UUID_OLD 0x03
#define BSON_SUBTYPE_UUID 0x04
#define BSON_SUBTYPE_MD5 0x05
#define BSON_SUBTYPE_USER 0x80

typedef struct BsonValue {
    uint8_t type;
    union {
        double dbl;
        int32_t i32;
        int64_t i64;
        bool boolean;
        int64_t datetime; /* milliseconds since the Unix epoch */
        struct {
            const char *data; /* NUL-terminated in the buffer; may contain NULs */
            uint32_t len;     /* without the terminator */
        } str;                /* string, code, symbol */
        struct {
            const uint8_t *data; /* the embedded document, length prefix included */
            uint32_t len;
        } doc; /* document, array */
        struct {
            const uint8_t *data;
            uint32_t len;
            uint8_t subtype;
        } bin;
        uint8_t oid[BSON_OID_SIZE];
        struct {
            const char *pattern;
            const char *options;
        } regex;
        struct {
            uint32_t increment;
            uint32_t seconds;
        } ts;
        uint8_t dec128[BSON_DEC128_SIZE]; /* raw little-endian IEEE 754-2008 BID */
        struct {
            const char *ns;
            uint32_t ns_len;
            uint8_t oid[BSON_OID_SIZE];
        } dbptr;
        struct {
            const char *code;
            uint32_t code_len;
            const uint8_t *scope;
            uint32_t scope_len;
        } codews;
    } v;
} BsonValue;

/* An owned, malloc'd document. */
typedef struct BsonDoc {
    uint8_t *data;
    size_t len;
} BsonDoc;

void bson_doc_free(BsonDoc *d);
int bson_doc_copy(BsonDoc *dst, const uint8_t *data, size_t len);

/* ---- value constructors ------------------------------------------------ */

static inline BsonValue bson_null(void) {
    BsonValue v;
    v.type = BSON_TYPE_NULL;
    v.v.i64 = 0;
    return v;
}
static inline BsonValue bson_int32(int32_t x) {
    BsonValue v;
    v.type = BSON_TYPE_INT32;
    v.v.i32 = x;
    return v;
}
static inline BsonValue bson_int64(int64_t x) {
    BsonValue v;
    v.type = BSON_TYPE_INT64;
    v.v.i64 = x;
    return v;
}
static inline BsonValue bson_double(double x) {
    BsonValue v;
    v.type = BSON_TYPE_DOUBLE;
    v.v.dbl = x;
    return v;
}
static inline BsonValue bson_bool(bool x) {
    BsonValue v;
    v.type = BSON_TYPE_BOOL;
    v.v.boolean = x;
    return v;
}
BsonValue bson_string(const char *s); /* s must be NUL-terminated */
BsonValue bson_string_n(const char *s, size_t len);
BsonValue bson_document_value(const uint8_t *doc, size_t len, bool is_array);

/* ---- reading ------------------------------------------------------------ */

/* Length declared in the first 4 bytes. */
uint32_t bson_declared_len(const uint8_t *data);

/* Full recursive check: declared length == len <= max_size, every element
 * well formed, nesting <= BSON_MAX_DEPTH. Returns NOSQLITE_OK,
 * NOSQLITE_ERR_DOC_INVALID or NOSQLITE_ERR_DOC_TOO_LARGE. */
int bson_validate(const uint8_t *data, size_t len, size_t max_size);

typedef struct BsonIter {
    const uint8_t *data;
    uint32_t len; /* declared length of the document */
    uint32_t pos; /* offset of the next element */
    const char *key;
    uint32_t key_len;
    BsonValue value;
    const uint8_t *elem; /* current element: type byte, key, value */
    uint32_t elem_len;
    bool error; /* malformed data was found; iteration stopped */
} BsonIter;

/* The declared length must be >= 5 and <= len. Returns false (and sets
 * it->error) otherwise. */
bool bson_iter_init(BsonIter *it, const uint8_t *data, size_t len);
/* Iterates an embedded document or array value. */
bool bson_iter_init_value(BsonIter *it, const BsonValue *container);
/* Advances to the next element. False at the end or on malformed data. */
bool bson_iter_next(BsonIter *it);

/* Top-level field lookup. */
bool bson_find(const uint8_t *doc, size_t len, const char *key, BsonValue *out);
bool bson_find_n(const uint8_t *doc, size_t len, const char *key, size_t key_len, BsonValue *out);
/* Dotted path ("a.b.0.c"): numeric components index arrays. */
bool bson_find_path(const uint8_t *doc, size_t len, const char *path, BsonValue *out);
/* Same, starting from a document or array value. */
bool bson_value_find_path(const BsonValue *container, const char *path, size_t path_len, BsonValue *out);

bool bson_is_empty(const uint8_t *doc, size_t len);
uint32_t bson_count_keys(const uint8_t *doc, size_t len);
/* Key of the first element (NULL for an empty document). */
const char *bson_first_key(const uint8_t *doc, size_t len);

/* ---- numbers and truthiness -------------------------------------------- */

bool bson_is_number(const BsonValue *v); /* int32, int64, double, decimal128 */
double bson_as_double(const BsonValue *v);
/* Exact conversion of an integral number (1, 1L, 1.0). */
bool bson_as_int64(const BsonValue *v, int64_t *out);
/* Aggregation truthiness: false, null, undefined and 0 are false. */
bool bson_is_truthy(const BsonValue *v);

/* ---- comparison (MongoDB order) ---------------------------------------- */

/* Canonical type rank: MinKey < Undefined < Null < numbers < strings <
 * objects < arrays < binary < ObjectId < bool < date < timestamp < regex <
 * DBPointer < code < code with scope < MaxKey. */
int bson_type_rank(uint8_t type);

/* < 0, 0, > 0. Numbers of different types compare by value. */
int bson_compare(const BsonValue *a, const BsonValue *b);
int bson_compare_docs(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen);
static inline bool bson_equal(const BsonValue *a, const BsonValue *b) {
    return bson_compare(a, b) == 0;
}

/* Canonical encoding used for hashing and equality: two values get the same
 * bytes exactly when bson_compare() says they are equal (1, 1L and 1.0 do).
 * Decimal128 values are encoded by their raw bytes. */
bool bson_key_append(Buf *out, const BsonValue *v);
uint64_t bson_hash(const void *data, size_t len); /* FNV-1a */

/* ---- builder ------------------------------------------------------------ */

typedef struct BsonBuilder {
    Buf buf;
    uint32_t start[BSON_MAX_DEPTH]; /* offset of each open document */
    uint32_t index[BSON_MAX_DEPTH]; /* next array index per level */
    uint8_t is_array[BSON_MAX_DEPTH];
    int depth; /* open levels; 1 = only the root */
    int error; /* sticky NOSQLITE_ERR_*; 0 while everything is fine */
    size_t max_size;
} BsonBuilder;

/* Starts a root document. max_size 0 means BSON_MAX_BUILD_SIZE. */
void bson_builder_init(BsonBuilder *b);
void bson_builder_init_max(BsonBuilder *b, size_t max_size);
void bson_builder_free(BsonBuilder *b);
/* Discards the contents and starts a new root document. */
void bson_builder_reset(BsonBuilder *b);
static inline int bson_builder_error(const BsonBuilder *b) {
    return b->error;
}
/* Size the document would have if finished now. */
size_t bson_builder_size(const BsonBuilder *b);

/* Inside arrays the key is ignored and "0", "1", ... are generated, so NULL
 * may be passed. Every append returns false once an error happened. */
bool bson_append_double(BsonBuilder *b, const char *key, double v);
bool bson_append_string(BsonBuilder *b, const char *key, const char *s);
bool bson_append_string_n(BsonBuilder *b, const char *key, const char *s, size_t len);
bool bson_append_document(BsonBuilder *b, const char *key, const uint8_t *doc, size_t len);
bool bson_append_array(BsonBuilder *b, const char *key, const uint8_t *arr, size_t len);
bool bson_append_binary(BsonBuilder *b, const char *key, uint8_t subtype, const void *data, size_t len);
bool bson_append_undefined(BsonBuilder *b, const char *key);
bool bson_append_oid(BsonBuilder *b, const char *key, const uint8_t oid[BSON_OID_SIZE]);
bool bson_append_bool(BsonBuilder *b, const char *key, bool v);
bool bson_append_datetime(BsonBuilder *b, const char *key, int64_t ms);
bool bson_append_null(BsonBuilder *b, const char *key);
bool bson_append_regex(BsonBuilder *b, const char *key, const char *pattern, const char *options);
bool bson_append_dbpointer(BsonBuilder *b, const char *key, const char *ns, const uint8_t oid[BSON_OID_SIZE]);
bool bson_append_code(BsonBuilder *b, const char *key, const char *code);
bool bson_append_symbol(BsonBuilder *b, const char *key, const char *symbol);
bool bson_append_codewscope(BsonBuilder *b, const char *key, const char *code, const uint8_t *scope,
                            size_t scope_len);
bool bson_append_int32(BsonBuilder *b, const char *key, int32_t v);
bool bson_append_timestamp(BsonBuilder *b, const char *key, uint32_t seconds, uint32_t increment);
bool bson_append_int64(BsonBuilder *b, const char *key, int64_t v);
bool bson_append_decimal128(BsonBuilder *b, const char *key, const uint8_t d[BSON_DEC128_SIZE]);
bool bson_append_minkey(BsonBuilder *b, const char *key);
bool bson_append_maxkey(BsonBuilder *b, const char *key);

/* Copies any value. */
bool bson_append_value(BsonBuilder *b, const char *key, const BsonValue *v);
/* Same with an explicit key length (the key needs no terminator). */
bool bson_append_value_n(BsonBuilder *b, const char *key, size_t key_len, const BsonValue *v);
/* Copies the iterator's current element, key included. */
bool bson_append_iter(BsonBuilder *b, const BsonIter *it);

/* Nested documents and arrays: begin ... end. */
bool bson_begin_document(BsonBuilder *b, const char *key);
bool bson_begin_document_n(BsonBuilder *b, const char *key, size_t key_len);
bool bson_begin_array(BsonBuilder *b, const char *key);
bool bson_begin_array_n(BsonBuilder *b, const char *key, size_t key_len);
bool bson_end(BsonBuilder *b);

/* Closes the root document and hands the bytes to the caller. Fails when
 * nested levels are still open or an append failed. The builder is reset to
 * an empty root document afterwards either way. */
int bson_builder_finish(BsonBuilder *b, BsonDoc *out);

/* Buffer offset where the next element will start, and rollback to such an
 * offset (used to replace the last appended element). Only valid at the same
 * nesting level. */
uint32_t bson_builder_mark(BsonBuilder *b);
void bson_builder_rollback(BsonBuilder *b, uint32_t mark);

/* ---- ObjectId ------------------------------------------------------------- */

/* 4-byte big-endian seconds, 5 random bytes per process, 3-byte counter. */
void bson_oid_generate(uint8_t out[BSON_OID_SIZE]);
void bson_oid_to_hex(const uint8_t oid[BSON_OID_SIZE], char out[25]);
bool bson_oid_from_hex(const char *hex, size_t len, uint8_t out[BSON_OID_SIZE]);
uint32_t bson_oid_seconds(const uint8_t oid[BSON_OID_SIZE]);

/* ---- Decimal128 (stored opaque, converted for display and comparison) ---- */

void bson_dec128_to_string(const uint8_t d[BSON_DEC128_SIZE], char out[BSON_DEC128_STRING]);
/* Accepts what bson_dec128_to_string produces plus "Inf"/"Infinity"/"NaN",
 * any case. Fails when the value would need rounding. */
bool bson_dec128_from_string(const char *s, size_t len, uint8_t out[BSON_DEC128_SIZE]);
double bson_dec128_to_double(const uint8_t d[BSON_DEC128_SIZE]);
bool bson_dec128_is_nan(const uint8_t d[BSON_DEC128_SIZE]);

/* ---- type names (the aliases accepted by $type) -------------------------- */

const char *bson_type_name(uint8_t type);
/* -1 when unknown. "number" is not a type and returns -1. */
int bson_type_from_name(const char *name, size_t len);

#endif /* NOSQLITE_BSON_H */
