#ifndef NOSQLITE_AGGREGATE_H
#define NOSQLITE_AGGREGATE_H

#include <stddef.h>

#include "../api/database.h"
#include "../bson/bson.h"
#include "../errors/error.h"

/*
 * Aggregation pipelines. Stages:
 *   $match $project $addFields $set $unset $sort $limit $skip $count $group
 *   $unwind $replaceRoot $replaceWith $sample $sortByCount
 *   $collStats $indexStats (must be the first stage)
 * $group accumulators: $sum $avg $min $max $first $last $push $addToSet
 * $count. Expressions are described in expr.h.
 *
 * Documents flow through the stages one at a time; $sort, $group, $count
 * and $sample hold their input until the end. A leading $match uses the
 * collection's indexes. New stages are a set of functions plus one line in
 * the table in aggregate.c.
 */

typedef struct DocList {
    BsonDoc *docs;
    size_t n, cap;
} DocList;

void doclist_free(DocList *l);
int doclist_add(DocList *l, BsonDoc *doc); /* takes ownership */

typedef struct AggOptions {
    const char *host; /* reported by $collStats / $indexStats; NULL = "localhost" */
} AggOptions;

/* Runs `pipeline` (a BSON array) over `c`; c may be NULL for a collection
 * that does not exist (the pipeline then sees no documents). Results are
 * appended to `out`. */
int aggregate_run(Collection *c, const uint8_t *pipeline, size_t len, const AggOptions *opts, DocList *out,
                  NsError *err);

#endif /* NOSQLITE_AGGREGATE_H */
