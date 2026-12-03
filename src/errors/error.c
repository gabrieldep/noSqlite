#include "error.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void ns_error_clear(NsError *e) {
    if (e != NULL) {
        e->code = 0;
        e->msg[0] = '\0';
        e->details_len = 0;
    }
}

int ns_error(NsError *e, int rc, int code, const char *fmt, ...) {
    if (e != NULL) {
        e->code = code;
        e->details_len = 0;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(e->msg, sizeof(e->msg), fmt, ap);
        va_end(ap);
    }
    return rc;
}

int ns_error_from_rc(NsError *e, int rc) {
    if (e == NULL || rc == NOSQLITE_OK || e->code != 0) {
        return rc;
    }
    int code;
    switch (rc) {
        case NOSQLITE_ERR_DOC_TOO_LARGE: code = MONGO_BSON_OBJECT_TOO_LARGE; break;
        case NOSQLITE_ERR_DOC_INVALID:
        case NOSQLITE_ERR_INVALID_ARGUMENT:
        case NOSQLITE_ERR_BAD_QUERY: code = MONGO_BAD_VALUE; break;
        case NOSQLITE_ERR_DUPLICATE_KEY: code = MONGO_DUPLICATE_KEY; break;
        case NOSQLITE_ERR_NOT_FOUND: code = MONGO_NAMESPACE_NOT_FOUND; break;
        case NOSQLITE_ERR_ALREADY_EXISTS: code = MONGO_NAMESPACE_EXISTS; break;
        default: code = MONGO_INTERNAL_ERROR; break;
    }
    return ns_error(e, rc, code, "%s", nosqlite_strerror(rc));
}

typedef struct CodeName {
    int code;
    const char *name;
} CodeName;

static const CodeName NAMES[] = {
    {MONGO_INTERNAL_ERROR, "InternalError"},
    {MONGO_BAD_VALUE, "BadValue"},
    {MONGO_NO_SUCH_KEY, "NoSuchKey"},
    {MONGO_FAILED_TO_PARSE, "FailedToParse"},
    {MONGO_UNAUTHORIZED, "Unauthorized"},
    {MONGO_TYPE_MISMATCH, "TypeMismatch"},
    {MONGO_AUTHENTICATION_FAILED, "AuthenticationFailed"},
    {MONGO_INVALID_LENGTH, "InvalidLength"},
    {MONGO_ILLEGAL_OPERATION, "IllegalOperation"},
    {MONGO_NAMESPACE_NOT_FOUND, "NamespaceNotFound"},
    {MONGO_INDEX_NOT_FOUND, "IndexNotFound"},
    {MONGO_PATH_NOT_VIABLE, "PathNotViable"},
    {MONGO_CONFLICTING_UPDATE_OPERATORS, "ConflictingUpdateOperators"},
    {MONGO_CURSOR_NOT_FOUND, "CursorNotFound"},
    {MONGO_NAMESPACE_EXISTS, "NamespaceExists"},
    {MONGO_DOLLAR_PREFIXED_FIELD_NAME, "DollarPrefixedFieldName"},
    {MONGO_INVALID_ID_FIELD, "InvalidIdField"},
    {MONGO_EMPTY_FIELD_NAME, "EmptyFieldName"},
    {MONGO_COMMAND_NOT_FOUND, "CommandNotFound"},
    {MONGO_IMMUTABLE_FIELD, "ImmutableField"},
    {MONGO_CANNOT_CREATE_INDEX, "CannotCreateIndex"},
    {MONGO_INDEX_ALREADY_EXISTS, "IndexAlreadyExists"},
    {MONGO_INVALID_OPTIONS, "InvalidOptions"},
    {MONGO_INVALID_NAMESPACE, "InvalidNamespace"},
    {MONGO_NO_REPLICATION_ENABLED, "NoReplicationEnabled"},
    {MONGO_INDEX_OPTIONS_CONFLICT, "IndexOptionsConflict"},
    {MONGO_INDEX_KEY_SPECS_CONFLICT, "IndexKeySpecsConflict"},
    {MONGO_OPERATION_FAILED, "OperationFailed"},
    {MONGO_COMMAND_NOT_SUPPORTED, "CommandNotSupported"},
    {MONGO_NOT_IMPLEMENTED, "NotImplemented"},
    {MONGO_CANNOT_INDEX_PARALLEL_ARRAYS, "CannotIndexParallelArrays"},
    {MONGO_QUERY_PLAN_KILLED, "QueryPlanKilled"},
    {MONGO_INVALID_INDEX_SPEC_OPTION, "InvalidIndexSpecificationOption"},
    {MONGO_QUERY_EXCEEDED_MEMORY_LIMIT, "QueryExceededMemoryLimitNoDiskUseAllowed"},
    {MONGO_BSON_OBJECT_TOO_LARGE, "BSONObjectTooLarge"},
    {MONGO_DUPLICATE_KEY, "DuplicateKey"},
    {MONGO_DATABASE_DIFFER_CASE, "DatabaseDifferCase"},
};

const char *mongo_code_name(int code, char buf[32]) {
    for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); i++) {
        if (NAMES[i].code == code) {
            return NAMES[i].name;
        }
    }
    snprintf(buf, 32, "Location%d", code);
    return buf;
}
