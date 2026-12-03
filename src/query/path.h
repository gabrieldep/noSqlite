#ifndef NOSQLITE_PATH_H
#define NOSQLITE_PATH_H

#include <stdbool.h>
#include <stddef.h>

#include "../bson/bson.h"

/*
 * Dotted paths with MongoDB's implicit array traversal ("a.b" on
 * {a: [{b: 1}, {b: 2}]} reaches 1 and 2).
 *
 * path_any() calls fn for every value the path reaches and stops as soon as
 * fn returns true:
 *  - when the value at the end of the path is an array, fn sees each element
 *    (from_array = true) and then the array itself, unless
 *    PATH_NO_LEAF_EXPANSION is set (only the array itself);
 *  - arrays in the middle of the path are traversed element by element, and
 *    a numeric component ("a.0.b") also indexes the array;
 *  - when nothing is reached (missing field, a scalar in the middle of the
 *    path, an array without matching elements) fn is called once with
 *    v == NULL ("missing").
 */

#define PATH_NO_LEAF_EXPANSION 1

typedef bool (*PathFn)(const BsonValue *v, bool from_array, void *ctx);

bool path_any(const uint8_t *doc, size_t len, const char *path, size_t path_len, int flags, PathFn fn, void *ctx);
bool path_any_value(const BsonValue *container, const char *path, size_t path_len, int flags, PathFn fn,
                    void *ctx);

/* "0", "12" but not "01" or "-1". */
bool path_is_index(const char *s, size_t len, uint32_t *out);

#endif /* NOSQLITE_PATH_H */
