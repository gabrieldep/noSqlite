#ifndef NOSQLITE_BUF_H
#define NOSQLITE_BUF_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "compat.h"

/*
 * Growable byte buffer. Allocation failures are sticky: after the first
 * failure every append is a no-op returning false and `oom` stays set, so a
 * sequence of appends can be checked once at the end.
 */
typedef struct Buf {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool oom;
} Buf;

void buf_init(Buf *b);
void buf_free(Buf *b);
void buf_clear(Buf *b); /* len = 0, keeps the memory */

bool buf_reserve(Buf *b, size_t extra);
bool buf_append(Buf *b, const void *data, size_t n);
bool buf_putc(Buf *b, char c);
bool buf_puts(Buf *b, const char *s);
bool buf_printf(Buf *b, const char *fmt, ...) NS_FORMAT_PRINTF(2, 3);
bool buf_vprintf(Buf *b, const char *fmt, va_list ap);

/* Returns a NUL-terminated view of the contents (the NUL is not counted in
 * len). NULL if memory ran out. */
const char *buf_cstr(Buf *b);

/* Transfers ownership of the bytes to the caller (who must free() them) and
 * resets the buffer. The result is NUL-terminated as a convenience. */
uint8_t *buf_detach(Buf *b, size_t *out_len);

#endif /* NOSQLITE_BUF_H */
