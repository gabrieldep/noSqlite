#ifndef NOSQLITE_STORAGE_ERROR_H
#define NOSQLITE_STORAGE_ERROR_H

#include <stdint.h>

#define NOSQLITE_OK 0

typedef enum {
    NOSQLITE_ERR_PAGE_NOT_FOUND = 1,
    NOSQLITE_ERR_DISK_READ_FAILURE,
    NOSQLITE_ERR_DISK_WRITE_FAILURE,
    NOSQLITE_ERR_FILE_CORRUPTED,
    NOSQLITE_ERR_PERMISSION_DENIED,
    NOSQLITE_ERR_INVALID_ARGUMENT,
    NOSQLITE_ERR_OUT_OF_MEMORY,
    NOSQLITE_ERR_NO_SPACE,            /* page (or slot array) has no room for the record */
    NOSQLITE_ERR_NOT_FOUND,           /* slot, document or collection does not exist */
    NOSQLITE_ERR_ALREADY_EXISTS,      /* duplicate collection or database name */
    NOSQLITE_ERR_DOC_INVALID,         /* malformed or unsupported document */
    NOSQLITE_ERR_DOC_TOO_LARGE,       /* document larger than the 16 MB limit */
    NOSQLITE_ERR_LOCKED,              /* file is locked by another process or handle */
    NOSQLITE_ERR_UNSUPPORTED_VERSION, /* file uses another format version (e.g. v1) */
    NOSQLITE_ERR_DUPLICATE_KEY,       /* _id or unique index violation */
    NOSQLITE_ERR_BAD_QUERY,           /* invalid filter, update, projection or pipeline */
    NOSQLITE_ERR_IO,                  /* other operating system error */
} StorageError;

/* Human-readable message for an error code (never returns NULL). */
static inline const char *nosqlite_strerror(int err) {
    switch (err) {
        case NOSQLITE_OK:                       return "ok";
        case NOSQLITE_ERR_PAGE_NOT_FOUND:       return "page not found";
        case NOSQLITE_ERR_DISK_READ_FAILURE:    return "disk read failure";
        case NOSQLITE_ERR_DISK_WRITE_FAILURE:   return "disk write failure";
        case NOSQLITE_ERR_FILE_CORRUPTED:       return "file corrupted";
        case NOSQLITE_ERR_PERMISSION_DENIED:    return "operation not permitted";
        case NOSQLITE_ERR_INVALID_ARGUMENT:     return "invalid argument";
        case NOSQLITE_ERR_OUT_OF_MEMORY:        return "out of memory";
        case NOSQLITE_ERR_NO_SPACE:             return "no space left in page";
        case NOSQLITE_ERR_NOT_FOUND:            return "not found";
        case NOSQLITE_ERR_ALREADY_EXISTS:       return "already exists";
        case NOSQLITE_ERR_DOC_INVALID:          return "invalid document";
        case NOSQLITE_ERR_DOC_TOO_LARGE:        return "document too large (limit is 16 MB)";
        case NOSQLITE_ERR_LOCKED:               return "database file is locked by another process";
        case NOSQLITE_ERR_UNSUPPORTED_VERSION:
            return "unsupported file format version (files from noSqlite v1 must be recreated)";
        case NOSQLITE_ERR_DUPLICATE_KEY:        return "duplicate key";
        case NOSQLITE_ERR_BAD_QUERY:            return "invalid query";
        case NOSQLITE_ERR_IO:                   return "input/output error";
        default:                                return "unknown error";
    }
}

#endif /* NOSQLITE_STORAGE_ERROR_H */
