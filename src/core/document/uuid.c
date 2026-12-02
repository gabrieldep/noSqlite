#define _CRT_RAND_S /* rand_s on Windows; must precede <stdlib.h> */

#include "uuid.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../errors/storage_error.h"

static int fill_random(uint8_t *buf, size_t len) {
#ifdef _WIN32
    for (size_t i = 0; i < len;) {
        unsigned int r;
        if (rand_s(&r) != 0) {
            return NOSQLITE_ERR_PERMISSION_DENIED;
        }
        for (int b = 0; b < 4 && i < len; b++, i++) {
            buf[i] = (uint8_t)(r >> (8 * b));
        }
    }
    return NOSQLITE_OK;
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (f == NULL) {
        return NOSQLITE_ERR_PERMISSION_DENIED;
    }
    size_t n = fread(buf, 1, len, f);
    fclose(f);
    return n == len ? NOSQLITE_OK : NOSQLITE_ERR_DISK_READ_FAILURE;
#endif
}

int uuid_generate(Uuid *out) {
    if (out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    int rc = fill_random(out->bytes, UUID_SIZE);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    out->bytes[6] = (uint8_t)((out->bytes[6] & 0x0F) | 0x40); /* version 4 */
    out->bytes[8] = (uint8_t)((out->bytes[8] & 0x3F) | 0x80); /* RFC 4122 variant */
    return NOSQLITE_OK;
}

void uuid_to_string(const Uuid *uuid, char out[UUID_STRING_SIZE]) {
    static const char hex[] = "0123456789abcdef";
    size_t pos = 0;
    for (int i = 0; i < UUID_SIZE; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            out[pos++] = '-';
        }
        out[pos++] = hex[uuid->bytes[i] >> 4];
        out[pos++] = hex[uuid->bytes[i] & 0x0F];
    }
    out[pos] = '\0';
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool uuid_parse(const char *text, Uuid *out) {
    if (text == NULL || out == NULL || strlen(text) != UUID_STRING_SIZE - 1) {
        return false;
    }
    Uuid tmp;
    size_t pos = 0;
    for (int i = 0; i < UUID_SIZE; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            if (text[pos++] != '-') {
                return false;
            }
        }
        int hi = hex_value(text[pos]);
        int lo = hex_value(text[pos + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        tmp.bytes[i] = (uint8_t)((hi << 4) | lo);
        pos += 2;
    }
    *out = tmp;
    return true;
}

bool uuid_equals(const Uuid *a, const Uuid *b) {
    return memcmp(a->bytes, b->bytes, UUID_SIZE) == 0;
}

bool uuid_is_nil(const Uuid *uuid) {
    for (int i = 0; i < UUID_SIZE; i++) {
        if (uuid->bytes[i] != 0) {
            return false;
        }
    }
    return true;
}
