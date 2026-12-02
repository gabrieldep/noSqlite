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
    NOSQLITE_ERR_NO_SPACE,        /* page (or slot array) has no room for the record */
    NOSQLITE_ERR_NOT_FOUND,       /* slot, document or collection does not exist */
    NOSQLITE_ERR_ALREADY_EXISTS,  /* duplicate _id or collection name */
    NOSQLITE_ERR_DOC_INVALID,     /* malformed or unsupported document */
    NOSQLITE_ERR_DOC_TOO_LARGE,   /* document does not fit in a single page */
} StorageError;

/* Human-readable message for an error code (never returns NULL). */
static inline const char *nosqlite_strerror(int err) {
    switch (err) {
        case NOSQLITE_OK:                     return "ok";
        case NOSQLITE_ERR_PAGE_NOT_FOUND:     return "page not found";
        case NOSQLITE_ERR_DISK_READ_FAILURE:  return "disk read failure";
        case NOSQLITE_ERR_DISK_WRITE_FAILURE: return "disk write failure";
        case NOSQLITE_ERR_FILE_CORRUPTED:     return "file corrupted";
        case NOSQLITE_ERR_PERMISSION_DENIED:  return "operation not permitted";
        case NOSQLITE_ERR_INVALID_ARGUMENT:   return "invalid argument";
        case NOSQLITE_ERR_OUT_OF_MEMORY:      return "out of memory";
        case NOSQLITE_ERR_NO_SPACE:           return "no space left in page";
        case NOSQLITE_ERR_NOT_FOUND:          return "not found";
        case NOSQLITE_ERR_ALREADY_EXISTS:     return "already exists";
        case NOSQLITE_ERR_DOC_INVALID:        return "invalid document";
        case NOSQLITE_ERR_DOC_TOO_LARGE:      return "document too large";
        default:                              return "unknown error";
    }
}

#endif /* NOSQLITE_STORAGE_ERROR_H */
