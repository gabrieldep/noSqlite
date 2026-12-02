#ifndef NOSQLITE_DOCUMENT_H
#define NOSQLITE_DOCUMENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>

#include "uuid.h"

/*
 * Binary document format (BSON-style, little-endian):
 *
 *   document := int32 total_size | element* | 0x00
 *   element  := type(1) | key (NUL-terminated, 1..255 bytes) | value
 *
 *   NULL   (1): no payload
 *   BOOL   (2): 1 byte (0 or 1)
 *   INT32  (3): 4 bytes
 *   INT64  (4): 8 bytes
 *   DOUBLE (5): 8 bytes, IEEE-754 bits
 *   STRING (6): uint32 n (bytes including the trailing NUL) | bytes | 0x00
 *   UUID   (7): 16 bytes
 *
 * total_size counts the size field itself and the final 0x00.
 */

#define DOC_ID_KEY "_id"
#define DOC_MAX_KEY_LEN 255

typedef enum DocType {
    DOC_NULL = 1,
    DOC_BOOL = 2,
    DOC_INT32 = 3,
    DOC_INT64 = 4,
    DOC_DOUBLE = 5,
    DOC_STRING = 6,
    DOC_UUID = 7
} DocType;

typedef struct DocValue {
    DocType type;
    union {
        bool boolean;
        int32_t i32;
        int64_t i64;
        double dbl;
        struct {
            const char *data; /* points into the document, NUL-terminated */
            uint32_t length;  /* without the NUL */
        } str;
        Uuid uuid;
    } as;
} DocValue;

/* ---- Builder ---------------------------------------------------------- */

typedef struct DocBuilder {
    uint8_t *buf;
    size_t len;
    size_t cap;
    int error; /* sticky: first failure is kept */
} DocBuilder;

void doc_builder_init(DocBuilder *b);
void doc_builder_free(DocBuilder *b);

int doc_builder_add_null(DocBuilder *b, const char *key);
int doc_builder_add_bool(DocBuilder *b, const char *key, bool value);
int doc_builder_add_int32(DocBuilder *b, const char *key, int32_t value);
int doc_builder_add_int64(DocBuilder *b, const char *key, int64_t value);
int doc_builder_add_double(DocBuilder *b, const char *key, double value);
int doc_builder_add_string(DocBuilder *b, const char *key, const char *value);
int doc_builder_add_uuid(DocBuilder *b, const char *key, const Uuid *value);

/* Finalizes the document. On success the caller owns *out_data (free()) and
 * the builder is reset. On failure the builder is left untouched. */
int doc_builder_finish(DocBuilder *b, uint8_t **out_data, size_t *out_len);

/* ---- Reading ---------------------------------------------------------- */

/* Full structural validation of an untrusted buffer. */
int doc_validate(const uint8_t *data, size_t len);

typedef struct DocIter {
    const uint8_t *data;
    size_t len;
    size_t pos;
} DocIter;

int doc_iter_init(DocIter *it, const uint8_t *data, size_t len);

/* Returns 1 and fills key/value when an element was read, 0 at the end of the
 * document, or a negative NOSQLITE_ERR_* (negated) on malformed data. */
int doc_iter_next(DocIter *it, const char **key, DocValue *value);

/* Finds the first element named key. NOSQLITE_ERR_NOT_FOUND if absent. */
int doc_get(const uint8_t *data, size_t len, const char *key, DocValue *out);

/* Reads the "_id" field as UUID. NOT_FOUND if absent, DOC_INVALID if it is
 * present with another type. */
int doc_get_id(const uint8_t *data, size_t len, Uuid *out);

/* Returns a malloc'd copy of the document guaranteed to contain an "_id" UUID
 * (generated and prepended when missing). The id is returned in out_id. */
int doc_ensure_id(const uint8_t *data, size_t len, uint8_t **out_data, size_t *out_len, Uuid *out_id);

/* Prints the document as JSON-like text (no trailing newline). */
void doc_print(FILE *out, const uint8_t *data, size_t len);

#endif /* NOSQLITE_DOCUMENT_H */
