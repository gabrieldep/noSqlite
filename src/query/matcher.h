#ifndef NOSQLITE_MATCHER_H
#define NOSQLITE_MATCHER_H

#include <stdbool.h>
#include <stddef.h>

#include "../bson/bson.h"
#include "../errors/error.h"

/*
 * Query filters (the MongoDB query language):
 *   comparison  $eq $ne $gt $gte $lt $lte $in $nin
 *   logical     $and $or $nor $not
 *   element     $exists $type
 *   array       $size $all $elemMatch
 *   evaluation  $regex (+ $options) $mod, and regex values ({name: /^an/})
 *   ignored     $comment
 * Dotted paths and MongoDB's array semantics apply ({tags: "x"} matches
 * {tags: ["x", "y"]}). Comparisons only match values of the same type
 * family (numbers compare across int32/int64/double/decimal).
 *
 * New operators are added to the table in matcher.c.
 */

typedef struct Matcher Matcher;

/* Compiles a filter document (the matcher keeps its own copy). NULL/empty
 * means "match everything". Errors use MongoDB codes (BadValue, ...). */
int matcher_compile(const uint8_t *filter, size_t len, Matcher **out, NsError *err);

bool matcher_matches(Matcher *m, const uint8_t *doc, size_t len);

/* True when the filter is empty. */
bool matcher_is_empty(const Matcher *m);

/* Set when a $regex hit its step limit while matching; the query layer
 * turns it into an error. */
bool matcher_failed(const Matcher *m, NsError *err);

/* The filter as compiled (for the planner). */
const uint8_t *matcher_filter(const Matcher *m, size_t *len);

void matcher_free(Matcher *m);

#endif /* NOSQLITE_MATCHER_H */
