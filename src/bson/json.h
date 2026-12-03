#ifndef NOSQLITE_JSON_H
#define NOSQLITE_JSON_H

/*
 * MongoDB Extended JSON v2 <-> BSON.
 *
 * The parser accepts plain JSON plus the Extended JSON wrappers, in both the
 * relaxed and the canonical form and the common legacy forms:
 *   {"$oid": "..."}  {"$date": "ISO-8601" | number | {"$numberLong": "..."}}
 *   {"$numberInt"|"$numberLong"|"$numberDouble"|"$numberDecimal": "..."}
 *   {"$binary": {"base64": "...", "subType": "hex"}}  {"$binary": "...", "$type": "hex"}
 *   {"$uuid": "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx"}
 *   {"$regularExpression": {"pattern": "...", "options": "..."}}  {"$regex": "...", "$options": "..."}
 *   {"$timestamp": {"t": n, "i": n}}  {"$minKey": 1}  {"$maxKey": 1}  {"$undefined": true}
 *   {"$symbol": "..."}  {"$code": "..."}  {"$code": "...", "$scope": {...}}
 *   {"$dbPointer": {"$ref": "...", "$id": {"$oid": "..."}}}
 * Plain JSON numbers become int32, int64 (when they do not fit) or double
 * (when they have a fraction or exponent).
 */

#include <stdbool.h>
#include <stddef.h>

#include "bson.h"

typedef struct JsonError {
    int line;   /* 1-based */
    int column; /* 1-based, in bytes */
    char message[160];
} JsonError;

/* Parses a JSON object. Only whitespace may follow it. Returns NOSQLITE_OK or
 * NOSQLITE_ERR_DOC_INVALID (err describes the problem; it may be NULL). */
int json_to_bson(const char *text, size_t len, BsonDoc *out, JsonError *err);

/* Accepts a top-level object or array (an array becomes a BSON array
 * document with keys "0", "1", ...). */
int json_to_bson_any(const char *text, size_t len, BsonDoc *out, bool *is_array, JsonError *err);

/* Length of the JSON value at the start of text (strings and nesting are
 * skipped correctly), or 0 if it is not a complete value. Used to split
 * command lines. */
size_t json_value_length(const char *text, size_t len);

#define JSON_RELAXED 0
#define JSON_CANONICAL 1 /* every number wrapped ($numberInt, $numberLong, ...) */
#define JSON_SPACED 2    /* "{ \"a\": 1, \"b\": [1, 2] }" instead of compact */

bool bson_to_json(Buf *out, const uint8_t *doc, size_t len, int flags);
bool bson_array_to_json(Buf *out, const uint8_t *arr, size_t len, int flags);
bool bson_value_to_json(Buf *out, const BsonValue *v, int flags);
/* malloc'd NUL-terminated text, or NULL when out of memory. */
char *bson_to_json_string(const uint8_t *doc, size_t len, int flags);

/* ISO-8601 helpers ("2024-01-02T03:04:05.678Z"; offsets like +01:00 are
 * accepted when parsing). */
void json_format_date(int64_t ms, char out[40]);
bool json_parse_date(const char *s, size_t len, int64_t *out_ms);

#endif /* NOSQLITE_JSON_H */
