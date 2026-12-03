#include "uuid.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../errors/storage_error.h"
#include "../platform/platform.h"

int uuid_generate(Uuid *out) {
    if (out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    int rc = plat_random_bytes(out->bytes, UUID_SIZE);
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
