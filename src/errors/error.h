#ifndef NOSQLITE_ERROR_H
#define NOSQLITE_ERROR_H

/*
 * Rich errors for the document layers. Functions return a NOSQLITE_ERR_* code
 * (storage_error.h) and, when the caller passes an NsError, also fill in a
 * MongoDB-compatible error code and a message, which the server sends as
 * {ok: 0, errmsg, code, codeName} and the CLI prints.
 */

#include <stddef.h>
#include <stdint.h>

#include "../core/util/compat.h"
#include "storage_error.h"

/* MongoDB error codes used by noSqlite (see mongo's error_codes.yml). */
enum {
    MONGO_INTERNAL_ERROR = 1,
    MONGO_BAD_VALUE = 2,
    MONGO_NO_SUCH_KEY = 4,
    MONGO_FAILED_TO_PARSE = 9,
    MONGO_UNAUTHORIZED = 13,
    MONGO_TYPE_MISMATCH = 14,
    MONGO_INVALID_LENGTH = 16,
    MONGO_AUTHENTICATION_FAILED = 18,
    MONGO_ILLEGAL_OPERATION = 20,
    MONGO_NAMESPACE_NOT_FOUND = 26,
    MONGO_INDEX_NOT_FOUND = 27,
    MONGO_PATH_NOT_VIABLE = 28,
    MONGO_CONFLICTING_UPDATE_OPERATORS = 40,
    MONGO_CURSOR_NOT_FOUND = 43,
    MONGO_NAMESPACE_EXISTS = 48,
    MONGO_DOLLAR_PREFIXED_FIELD_NAME = 52,
    MONGO_INVALID_ID_FIELD = 53,
    MONGO_EMPTY_FIELD_NAME = 56,
    MONGO_COMMAND_NOT_FOUND = 59,
    MONGO_IMMUTABLE_FIELD = 66,
    MONGO_CANNOT_CREATE_INDEX = 67,
    MONGO_INDEX_ALREADY_EXISTS = 68,
    MONGO_INVALID_OPTIONS = 72,
    MONGO_INVALID_NAMESPACE = 73,
    MONGO_NO_REPLICATION_ENABLED = 76,
    MONGO_INDEX_OPTIONS_CONFLICT = 85,
    MONGO_INDEX_KEY_SPECS_CONFLICT = 86,
    MONGO_OPERATION_FAILED = 96,
    MONGO_COMMAND_NOT_SUPPORTED = 115,
    MONGO_NOT_IMPLEMENTED = 238,
    MONGO_CANNOT_INDEX_PARALLEL_ARRAYS = 171,
    MONGO_QUERY_PLAN_KILLED = 175,
    MONGO_INVALID_INDEX_SPEC_OPTION = 197,
    MONGO_QUERY_EXCEEDED_MEMORY_LIMIT = 292,
    MONGO_BSON_OBJECT_TOO_LARGE = 10334,
    MONGO_DUPLICATE_KEY = 11000,
    MONGO_DATABASE_DIFFER_CASE = 13297,
    MONGO_UNRECOGNIZED_PIPELINE_STAGE = 40324,
};

#define NS_ERROR_MSG_SIZE 512
#define NS_ERROR_DETAILS_SIZE 1024

typedef struct NsError {
    int code;                    /* MongoDB code, 0 when unset */
    char msg[NS_ERROR_MSG_SIZE]; /* human readable */
    /* Optional BSON document with extra reply fields (for duplicate keys:
     * {keyPattern: ..., keyValue: ...}); details_len 0 when absent. */
    uint8_t details[NS_ERROR_DETAILS_SIZE];
    size_t details_len;
} NsError;

void ns_error_clear(NsError *e);

/* Fills e (when not NULL) and returns rc, so callers can write
 * `return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE, "...")`. */
int ns_error(NsError *e, int rc, int code, const char *fmt, ...) NS_FORMAT_PRINTF(4, 5);

/* Fills e from a plain storage error code when nothing more specific was
 * set. Returns rc. */
int ns_error_from_rc(NsError *e, int rc);

/* "BadValue", "DuplicateKey", ... or "Location<code>" for codes without a
 * name. The returned pointer may refer to a static buffer per thread. */
const char *mongo_code_name(int code, char buf[32]);

#endif /* NOSQLITE_ERROR_H */
