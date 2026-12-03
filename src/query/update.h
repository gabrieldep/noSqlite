#ifndef NOSQLITE_UPDATE_H
#define NOSQLITE_UPDATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../bson/bson.h"
#include "../errors/error.h"

/*
 * Update documents: either operators
 *   $set $unset $inc $mul $min $max $rename $currentDate $setOnInsert
 *   $push (with $each $position $slice $sort) $addToSet (with $each)
 *   $pull $pullAll $pop
 * or a replacement document (no $ keys), which keeps the original _id.
 *
 * Paths are dotted; numeric components address array elements. Two
 * operators touching the same path, or one path inside another, is an error
 * (ConflictingUpdateOperators, 40); changing _id is an error
 * (ImmutableField, 66). New operators are one function plus one table entry
 * in update.c.
 */

typedef struct Update Update;

int update_compile(const uint8_t *spec, size_t len, Update **out, NsError *err);
bool update_is_replacement(const Update *u);

/* Applies the update to `doc` (which must have an _id unless it is a new
 * document being upserted). `inserting` enables $setOnInsert. */
int update_apply(const Update *u, const uint8_t *doc, size_t len, bool inserting, BsonDoc *out, NsError *err);

void update_free(Update *u);

#endif /* NOSQLITE_UPDATE_H */
