#ifndef NOSQLITE_UUID_H
#define NOSQLITE_UUID_H

#include <stdbool.h>
#include <stdint.h>

#define UUID_SIZE 16
#define UUID_STRING_SIZE 37 /* 36 chars + NUL */

typedef struct Uuid {
    uint8_t bytes[UUID_SIZE];
} Uuid;

/* Generates a random (version 4) UUID. Returns NOSQLITE_OK or an error. */
int uuid_generate(Uuid *out);

/* Writes the canonical lowercase form "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx". */
void uuid_to_string(const Uuid *uuid, char out[UUID_STRING_SIZE]);

/* Parses the canonical form (case-insensitive). Returns false on bad input. */
bool uuid_parse(const char *text, Uuid *out);

bool uuid_equals(const Uuid *a, const Uuid *b);
bool uuid_is_nil(const Uuid *uuid);

#endif /* NOSQLITE_UUID_H */
