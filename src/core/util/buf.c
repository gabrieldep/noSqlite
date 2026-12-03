#include "buf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void buf_init(Buf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = false;
}

void buf_free(Buf *b) {
    free(b->data);
    buf_init(b);
}

void buf_clear(Buf *b) {
    b->len = 0;
}

bool buf_reserve(Buf *b, size_t extra) {
    if (b->oom) {
        return false;
    }
    if (extra > SIZE_MAX - b->len - 1) {
        b->oom = true;
        return false;
    }
    size_t need = b->len + extra + 1; /* +1 keeps room for buf_cstr's NUL */
    if (need <= b->cap) {
        return true;
    }
    size_t cap = b->cap ? b->cap : 64;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    uint8_t *grown = realloc(b->data, cap);
    if (grown == NULL) {
        b->oom = true;
        return false;
    }
    b->data = grown;
    b->cap = cap;
    return true;
}

bool buf_append(Buf *b, const void *data, size_t n) {
    if (n == 0) {
        return !b->oom;
    }
    if (!buf_reserve(b, n)) {
        return false;
    }
    memcpy(b->data + b->len, data, n);
    b->len += n;
    return true;
}

bool buf_putc(Buf *b, char c) {
    if (!buf_reserve(b, 1)) {
        return false;
    }
    b->data[b->len++] = (uint8_t)c;
    return true;
}

bool buf_puts(Buf *b, const char *s) {
    return buf_append(b, s, strlen(s));
}

bool buf_vprintf(Buf *b, const char *fmt, va_list ap) {
    if (b->oom) {
        return false;
    }
    va_list copy;
    va_copy(copy, ap);
    char small[256];
    int n = vsnprintf(small, sizeof(small), fmt, copy);
    va_end(copy);
    if (n < 0) {
        return false;
    }
    if ((size_t)n < sizeof(small)) {
        return buf_append(b, small, (size_t)n);
    }
    if (!buf_reserve(b, (size_t)n)) {
        return false;
    }
    vsnprintf((char *)b->data + b->len, (size_t)n + 1, fmt, ap);
    b->len += (size_t)n;
    return true;
}

bool buf_printf(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    bool ok = buf_vprintf(b, fmt, ap);
    va_end(ap);
    return ok;
}

const char *buf_cstr(Buf *b) {
    if (!buf_reserve(b, 0)) {
        return NULL;
    }
    b->data[b->len] = '\0';
    return (const char *)b->data;
}

uint8_t *buf_detach(Buf *b, size_t *out_len) {
    if (buf_cstr(b) == NULL) {
        return NULL;
    }
    uint8_t *data = b->data;
    if (out_len != NULL) {
        *out_len = b->len;
    }
    buf_init(b);
    return data;
}
