#ifndef NOSQLITE_PROJECTION_H
#define NOSQLITE_PROJECTION_H

#include <stdbool.h>
#include <stddef.h>

#include "../bson/bson.h"
#include "../errors/error.h"

/*
 * Projections: find() projections, the $project stage and $addFields/$set.
 *
 *   inclusion  {name: 1, "dono.nome": 1}        _id is kept unless {_id: 0}
 *   exclusion  {senha: 0, "dono.cpf": 0}
 *   computed   {total: {$add: ["$a", "$b"]}, nome: "$dono.nome"}
 *
 * Mixing inclusion and exclusion (other than _id) is an error, as in MongoDB
 * (codes 31253 / 31254). Paths through arrays of documents apply to every
 * element. In PROJ_ADD_FIELDS mode every value is an expression (1 means the
 * number 1) and the rest of the document is kept.
 */

typedef enum { PROJ_FIND, PROJ_PROJECT, PROJ_ADD_FIELDS } ProjMode;

typedef struct Projection Projection;

/* NULL/empty spec in PROJ_FIND mode gives *out == NULL (no projection). */
int projection_compile(const uint8_t *spec, size_t len, ProjMode mode, Projection **out, NsError *err);
int projection_apply(const Projection *p, const uint8_t *doc, size_t len, BsonDoc *out, NsError *err);
void projection_free(Projection *p);

#endif /* NOSQLITE_PROJECTION_H */
