#ifndef NOSQLITE_EXPR_H
#define NOSQLITE_EXPR_H

#include <stdbool.h>
#include <stddef.h>

#include "../bson/bson.h"
#include "../errors/error.h"

/*
 * Aggregation expressions: "$field.path", "$$ROOT", "$$CURRENT", "$$REMOVE",
 * "$$NOW", literals, nested objects and arrays, and operators:
 *   arithmetic  $add $subtract $multiply $divide $mod $abs
 *   string      $concat $toLower $toUpper
 *   conditional $cond $ifNull
 *   comparison  $eq $ne $gt $gte $lt $lte $cmp
 *   boolean     $and $or $not
 *   array       $size $arrayElemAt $in
 *   conversion  $toDouble $toInt $toLong $toBool $toString
 *   documents   $objectToArray $arrayToObject $bsonSize
 *   others      $literal $type $sum $avg $min $max (on arrays or lists)
 * New operators are one function plus one line in the table in expr.c.
 */

typedef struct Expr Expr;

/* A computed value: `v` points into `own` (computed values) or into the
 * input document. `missing` is set for paths that reach nothing and for
 * $$REMOVE. */
typedef struct XValue {
    BsonValue v;
    bool missing;
    uint8_t *own;
} XValue;

void xvalue_free(XValue *x);

typedef struct ExprVars {
    const uint8_t *root; /* $$ROOT and $$CURRENT */
    size_t root_len;
    int64_t now_ms; /* $$NOW */
} ExprVars;

int expr_compile(const BsonValue *spec, Expr **out, NsError *err);
int expr_eval(const Expr *e, const ExprVars *vars, XValue *out, NsError *err);
void expr_free(Expr *e);

/* "$path" strings and {$operator: ...} objects are expressions; numbers,
 * booleans and plain objects are not (projections treat them specially). */
bool expr_is_operator_object(const BsonValue *spec);

/* Numeric helpers shared with the $group accumulators. */
bool expr_number_add(BsonValue *acc, const BsonValue *x);

#endif /* NOSQLITE_EXPR_H */
