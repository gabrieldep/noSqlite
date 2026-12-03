#include "aggregate.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/index/primary_index.h"
#include "../core/util/buf.h"
#include "../errors/storage_error.h"
#include "../platform/platform.h"
#include "expr.h"
#include "matcher.h"
#include "projection.h"
#include "query.h"
#include "sort.h"

#define AGG_MEMORY_LIMIT (100u * 1024u * 1024u)

/* ---- document lists ------------------------------------------------------------- */

void doclist_free(DocList *l) {
    if (l == NULL) {
        return;
    }
    for (size_t i = 0; i < l->n; i++) {
        bson_doc_free(&l->docs[i]);
    }
    free(l->docs);
    l->docs = NULL;
    l->n = l->cap = 0;
}

int doclist_add(DocList *l, BsonDoc *doc) {
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 16;
        BsonDoc *grown = realloc(l->docs, cap * sizeof(BsonDoc));
        if (grown == NULL) {
            bson_doc_free(doc);
            return NOSQLITE_ERR_OUT_OF_MEMORY;
        }
        l->docs = grown;
        l->cap = cap;
    }
    l->docs[l->n++] = *doc;
    doc->data = NULL;
    doc->len = 0;
    return NOSQLITE_OK;
}

/* ---- pipeline plumbing ------------------------------------------------------------ */

typedef struct Pipeline Pipeline;
typedef struct Stage Stage;

typedef struct StageDef {
    const char *name;
    int (*create)(Stage *st, const BsonValue *spec, NsError *err);
    int (*push)(Stage *st, BsonDoc *doc, NsError *err); /* takes ownership of doc */
    int (*finish)(Stage *st, NsError *err);             /* end of input */
    void (*destroy)(Stage *st);
    bool source; /* produces documents itself; must be the first stage */
} StageDef;

struct Stage {
    const StageDef *def;
    void *state;
    int index;
    Pipeline *p;
};

struct Pipeline {
    Stage *stages;
    size_t n;
    Collection *c;
    const char *host;
    DocList *out;
    int max_satisfied; /* highest index of a stage that needs no more input */
    BsonDoc *specs;    /* specs synthesized by rewrites ($sortByCount) */
    size_t nspecs;
};

static int emit(Stage *st, BsonDoc *doc, NsError *err) {
    Pipeline *p = st->p;
    size_t next = (size_t)(st->index + 1);
    if (next >= p->n) {
        int rc = doclist_add(p->out, doc);
        return rc == NOSQLITE_OK ? NOSQLITE_OK : ns_error_from_rc(err, rc);
    }
    return p->stages[next].def->push(&p->stages[next], doc, err);
}

/* True when a later stage needs no more documents. */
static bool downstream_satisfied(const Stage *st) {
    return st->p->max_satisfied > st->index;
}

static int finish_next(Stage *st, NsError *err) {
    size_t next = (size_t)(st->index + 1);
    if (next >= st->p->n) {
        return NOSQLITE_OK;
    }
    return st->p->stages[next].def->finish(&st->p->stages[next], err);
}

static int stage_finish_plain(Stage *st, NsError *err) {
    return finish_next(st, err);
}

static int stage_error(NsError *err, int code, const char *fmt, const char *arg) {
    return ns_error(err, NOSQLITE_ERR_BAD_QUERY, code, fmt, arg);
}

static bool positive_integer(const BsonValue *v, int64_t *out) {
    return bson_is_number(v) && bson_as_int64(v, out);
}

/* ---- $match ------------------------------------------------------------------------ */

static int match_create(Stage *st, const BsonValue *spec, NsError *err) {
    if (spec->type != BSON_TYPE_DOCUMENT) {
        return stage_error(err, 15959, "the match filter must be an expression in an object%s", "");
    }
    Matcher *m = NULL;
    int rc = matcher_compile(spec->v.doc.data, spec->v.doc.len, &m, err);
    st->state = m;
    return rc;
}

static int match_push(Stage *st, BsonDoc *doc, NsError *err) {
    Matcher *m = st->state;
    bool ok = matcher_matches(m, doc->data, doc->len);
    if (matcher_failed(m, err)) {
        bson_doc_free(doc);
        return NOSQLITE_ERR_BAD_QUERY;
    }
    if (!ok) {
        bson_doc_free(doc);
        return NOSQLITE_OK;
    }
    return emit(st, doc, err);
}

static void match_destroy(Stage *st) {
    matcher_free(st->state);
}

/* ---- $project $addFields $set $unset ------------------------------------------------- */

static int projection_push(Stage *st, BsonDoc *doc, NsError *err) {
    BsonDoc out = {0};
    int rc = projection_apply(st->state, doc->data, doc->len, &out, err);
    bson_doc_free(doc);
    return rc != NOSQLITE_OK ? rc : emit(st, &out, err);
}

static void projection_destroy(Stage *st) {
    projection_free(st->state);
}

static int project_create(Stage *st, const BsonValue *spec, NsError *err) {
    if (spec->type != BSON_TYPE_DOCUMENT) {
        return stage_error(err, 15969, "$project specification must be an object%s", "");
    }
    Projection *p = NULL;
    int rc = projection_compile(spec->v.doc.data, spec->v.doc.len, PROJ_PROJECT, &p, err);
    st->state = p;
    return rc;
}

static int add_fields_create(Stage *st, const BsonValue *spec, NsError *err) {
    if (spec->type != BSON_TYPE_DOCUMENT) {
        return stage_error(err, 40272, "$addFields specification stage must be an object%s", "");
    }
    Projection *p = NULL;
    int rc = projection_compile(spec->v.doc.data, spec->v.doc.len, PROJ_ADD_FIELDS, &p, err);
    st->state = p;
    return rc;
}

static int unset_create(Stage *st, const BsonValue *spec, NsError *err) {
    BsonBuilder b;
    bson_builder_init(&b);
    int rc = NOSQLITE_OK;
    if (spec->type == BSON_TYPE_STRING) {
        bson_append_int32(&b, spec->v.str.data, 0);
    } else if (spec->type == BSON_TYPE_ARRAY && !bson_is_empty(spec->v.doc.data, spec->v.doc.len)) {
        BsonIter it;
        bson_iter_init_value(&it, spec);
        while (rc == NOSQLITE_OK && bson_iter_next(&it)) {
            if (it.value.type != BSON_TYPE_STRING) {
                rc = stage_error(err, 31002, "$unset specification must be a string or an array containing only string values%s", "");
            } else {
                bson_append_int32(&b, it.value.v.str.data, 0);
            }
        }
    } else {
        rc = stage_error(err, 31002, "$unset specification must be a string or an array with at least one field%s", "");
    }
    BsonDoc proj = {0};
    if (rc == NOSQLITE_OK) {
        rc = bson_builder_finish(&b, &proj);
    }
    bson_builder_free(&b);
    Projection *p = NULL;
    if (rc == NOSQLITE_OK) {
        rc = projection_compile(proj.data, proj.len, PROJ_PROJECT, &p, err);
    }
    bson_doc_free(&proj);
    st->state = p;
    return rc;
}

/* ---- $limit $skip -------------------------------------------------------------------- */

typedef struct Counter {
    int64_t limit;
    int64_t seen;
} Counter;

static int counter_create(Stage *st, const BsonValue *spec, NsError *err, bool is_limit) {
    int64_t n;
    if (!positive_integer(spec, &n)) {
        return stage_error(err, is_limit ? 15957 : 15972, is_limit ? "the limit must be specified as a number%s"
                                                                   : "Argument to $skip must be a number%s", "");
    }
    if (is_limit ? n <= 0 : n < 0) {
        return stage_error(err, is_limit ? 15958 : 15956, is_limit ? "the limit must be positive%s"
                                                                   : "Argument to $skip cannot be negative%s", "");
    }
    Counter *c = calloc(1, sizeof(Counter));
    if (c == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    c->limit = n;
    st->state = c;
    return NOSQLITE_OK;
}

static int limit_create(Stage *st, const BsonValue *spec, NsError *err) {
    return counter_create(st, spec, err, true);
}

static int skip_create(Stage *st, const BsonValue *spec, NsError *err) {
    return counter_create(st, spec, err, false);
}

static int limit_push(Stage *st, BsonDoc *doc, NsError *err) {
    Counter *c = st->state;
    if (c->seen >= c->limit) {
        bson_doc_free(doc);
        return NOSQLITE_OK;
    }
    c->seen++;
    if (c->seen == c->limit && st->p->max_satisfied < st->index) {
        st->p->max_satisfied = st->index;
    }
    return emit(st, doc, err);
}

static int skip_push(Stage *st, BsonDoc *doc, NsError *err) {
    Counter *c = st->state;
    if (c->seen < c->limit) {
        c->seen++;
        bson_doc_free(doc);
        return NOSQLITE_OK;
    }
    return emit(st, doc, err);
}

static void free_state(Stage *st) {
    free(st->state);
}

/* ---- $sort --------------------------------------------------------------------------- */

typedef struct SortState {
    SortSpec spec;
    DocList docs;
    uint64_t memory;
} SortState;

static int sort_create(Stage *st, const BsonValue *spec, NsError *err) {
    if (spec->type != BSON_TYPE_DOCUMENT) {
        return stage_error(err, 15973, "the $sort key specification must be an object%s", "");
    }
    SortState *s = calloc(1, sizeof(SortState));
    if (s == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    st->state = s;
    int rc = sort_spec_parse(spec->v.doc.data, spec->v.doc.len, &s->spec, err);
    if (rc == NOSQLITE_OK && s->spec.n == 0 && s->spec.natural == 0) {
        rc = stage_error(err, 15976, "$sort stage must have at least one sort key%s", "");
    }
    return rc;
}

static int sort_push(Stage *st, BsonDoc *doc, NsError *err) {
    SortState *s = st->state;
    s->memory += doc->len;
    if (s->memory > AGG_MEMORY_LIMIT) {
        bson_doc_free(doc);
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_QUERY_EXCEEDED_MEMORY_LIMIT,
                        "Sort exceeded memory limit of %u bytes, but did not opt in to external sorting.",
                        AGG_MEMORY_LIMIT);
    }
    int rc = doclist_add(&s->docs, doc);
    return rc == NOSQLITE_OK ? NOSQLITE_OK : ns_error_from_rc(err, rc);
}

static int sort_finish(Stage *st, NsError *err) {
    SortState *s = st->state;
    int rc = sort_docs(&s->spec, s->docs.docs, s->docs.n);
    for (size_t i = 0; rc == NOSQLITE_OK && i < s->docs.n; i++) {
        if (downstream_satisfied(st)) {
            break;
        }
        rc = emit(st, &s->docs.docs[i], err);
    }
    doclist_free(&s->docs);
    return rc != NOSQLITE_OK ? rc : finish_next(st, err);
}

static void sort_destroy(Stage *st) {
    SortState *s = st->state;
    if (s != NULL) {
        sort_spec_free(&s->spec);
        doclist_free(&s->docs);
        free(s);
    }
}

/* ---- $count ----------------------------------------------------------------------------- */

typedef struct CountState {
    char *field;
    int64_t n;
} CountState;

static int count_create(Stage *st, const BsonValue *spec, NsError *err) {
    if (spec->type != BSON_TYPE_STRING || spec->v.str.len == 0) {
        return stage_error(err, 40156, "the count field must be a non-empty string%s", "");
    }
    if (spec->v.str.data[0] == '$') {
        return stage_error(err, 40158, "the count field cannot be a $-prefixed path%s", "");
    }
    if (memchr(spec->v.str.data, '.', spec->v.str.len) != NULL) {
        return stage_error(err, 40160, "the count field cannot contain '.'%s", "");
    }
    CountState *s = calloc(1, sizeof(CountState));
    if (s == NULL || (s->field = malloc(spec->v.str.len + 1)) == NULL) {
        free(s);
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    memcpy(s->field, spec->v.str.data, spec->v.str.len + 1);
    st->state = s;
    return NOSQLITE_OK;
}

static int count_push(Stage *st, BsonDoc *doc, NsError *err) {
    (void)err;
    ((CountState *)st->state)->n++;
    bson_doc_free(doc);
    return NOSQLITE_OK;
}

static int count_finish(Stage *st, NsError *err) {
    CountState *s = st->state;
    int rc = NOSQLITE_OK;
    if (s->n > 0) {
        BsonBuilder b;
        bson_builder_init(&b);
        if (s->n <= INT32_MAX) {
            bson_append_int32(&b, s->field, (int32_t)s->n);
        } else {
            bson_append_int64(&b, s->field, s->n);
        }
        BsonDoc d = {0};
        rc = bson_builder_finish(&b, &d);
        bson_builder_free(&b);
        rc = rc == NOSQLITE_OK ? emit(st, &d, err) : ns_error_from_rc(err, rc);
    }
    return rc != NOSQLITE_OK ? rc : finish_next(st, err);
}

static void count_destroy(Stage *st) {
    CountState *s = st->state;
    if (s != NULL) {
        free(s->field);
        free(s);
    }
}

/* ---- $group ----------------------------------------------------------------------------- */

typedef enum { ACC_SUM, ACC_AVG, ACC_MIN, ACC_MAX, ACC_FIRST, ACC_LAST, ACC_PUSH, ACC_ADD_TO_SET, ACC_COUNT } AccKind;

typedef struct AccName {
    const char *name;
    AccKind kind;
} AccName;

static const AccName ACCUMULATORS[] = {
    {"$sum", ACC_SUM},     {"$avg", ACC_AVG},   {"$min", ACC_MIN},   {"$max", ACC_MAX},
    {"$first", ACC_FIRST}, {"$last", ACC_LAST}, {"$push", ACC_PUSH}, {"$addToSet", ACC_ADD_TO_SET},
    {"$count", ACC_COUNT},
};

typedef struct AccDef {
    AccKind kind;
    char *field;
    Expr *expr;
} AccDef;

typedef struct AccState {
    BsonValue num; /* $sum, $avg (running sum) */
    int64_t count;
    BsonDoc held; /* $min $max $first $last: {"v": value} */
    bool have;
    BsonBuilder list; /* $push $addToSet */
    bool list_ready;
    PrimaryIndex *set; /* $addToSet */
} AccState;

typedef struct Group {
    BsonDoc key; /* {"v": _id value} */
    AccState *acc;
} Group;

typedef struct GroupState {
    Expr *id;
    AccDef *accs;
    size_t nacc;
    PrimaryIndex *map; /* canonical key -> group number (in page_id) */
    Group *groups;
    size_t ngroups, cap;
    uint64_t memory;
    Buf key;
} GroupState;

static void group_destroy(Stage *st) {
    GroupState *g = st->state;
    if (g == NULL) {
        return;
    }
    expr_free(g->id);
    for (size_t i = 0; i < g->ngroups; i++) {
        bson_doc_free(&g->groups[i].key);
        for (size_t a = 0; a < g->nacc; a++) {
            AccState *s = &g->groups[i].acc[a];
            bson_doc_free(&s->held);
            if (s->list_ready) {
                bson_builder_free(&s->list);
            }
            primary_index_destroy(s->set);
        }
        free(g->groups[i].acc);
    }
    free(g->groups);
    for (size_t a = 0; a < g->nacc; a++) {
        free(g->accs[a].field);
        expr_free(g->accs[a].expr);
    }
    free(g->accs);
    primary_index_destroy(g->map);
    buf_free(&g->key);
    free(g);
}

static int group_create(Stage *st, const BsonValue *spec, NsError *err) {
    if (spec->type != BSON_TYPE_DOCUMENT) {
        return stage_error(err, 15947, "a group's fields must be specified in an object%s", "");
    }
    GroupState *g = calloc(1, sizeof(GroupState));
    if (g == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    st->state = g;
    buf_init(&g->key);
    g->map = primary_index_create();
    size_t nfields = bson_count_keys(spec->v.doc.data, spec->v.doc.len);
    g->accs = calloc(nfields + 1, sizeof(AccDef));
    if (g->map == NULL || g->accs == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    bool has_id = false;
    BsonIter it;
    bson_iter_init_value(&it, spec);
    while (bson_iter_next(&it)) {
        if (strcmp(it.key, "_id") == 0) {
            has_id = true;
            int rc = expr_compile(&it.value, &g->id, err);
            if (rc != NOSQLITE_OK) {
                return rc;
            }
            continue;
        }
        if (it.key[0] == '$' || memchr(it.key, '.', it.key_len) != NULL) {
            return stage_error(err, 16414, "The field name '%s' cannot be an operator name or contain a '.'", it.key);
        }
        if (it.value.type != BSON_TYPE_DOCUMENT || bson_count_keys(it.value.v.doc.data, it.value.v.doc.len) != 1) {
            return stage_error(err, 40234, "The field '%s' must be an accumulator object", it.key);
        }
        BsonIter acc;
        bson_iter_init_value(&acc, &it.value);
        bson_iter_next(&acc);
        const AccName *found = NULL;
        for (size_t i = 0; i < sizeof(ACCUMULATORS) / sizeof(ACCUMULATORS[0]); i++) {
            if (strcmp(ACCUMULATORS[i].name, acc.key) == 0) {
                found = &ACCUMULATORS[i];
            }
        }
        if (found == NULL) {
            return stage_error(err, 15952, "unknown group operator '%s'", acc.key);
        }
        AccDef *d = &g->accs[g->nacc++];
        d->kind = found->kind;
        d->field = malloc(it.key_len + 1);
        if (d->field == NULL) {
            return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        }
        memcpy(d->field, it.key, it.key_len + 1);
        if (d->kind == ACC_COUNT) {
            if (acc.value.type != BSON_TYPE_DOCUMENT || !bson_is_empty(acc.value.v.doc.data, acc.value.v.doc.len)) {
                return stage_error(err, 5732600, "$count takes no arguments, i.e. $count:{}%s", "");
            }
            continue;
        }
        int rc = expr_compile(&acc.value, &d->expr, err);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    if (!has_id) {
        return stage_error(err, 15955, "a group specification must include an _id%s", "");
    }
    return NOSQLITE_OK;
}

static int hold(BsonDoc *held, const BsonValue *v) {
    bson_doc_free(held);
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_value(&b, "v", v);
    int rc = bson_builder_finish(&b, held);
    bson_builder_free(&b);
    return rc;
}

static BsonValue held_value(const BsonDoc *held) {
    BsonValue v = bson_null();
    if (held->data != NULL) {
        bson_find(held->data, held->len, "v", &v);
    }
    return v;
}

static int accumulate(GroupState *g, AccState *s, const AccDef *d, const ExprVars *vars, NsError *err) {
    if (d->kind == ACC_COUNT) {
        s->count++;
        return NOSQLITE_OK;
    }
    XValue x;
    int rc = expr_eval(d->expr, vars, &x, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    BsonValue v = x.missing ? bson_null() : x.v;
    switch (d->kind) {
        case ACC_SUM:
        case ACC_AVG:
            if (!x.missing && bson_is_number(&v)) {
                expr_number_add(&s->num, &v);
                s->count++;
            }
            break;
        case ACC_MIN:
        case ACC_MAX:
            if (!x.missing && v.type != BSON_TYPE_NULL && v.type != BSON_TYPE_UNDEFINED) {
                BsonValue cur = held_value(&s->held);
                int c = s->have ? bson_compare(&v, &cur) : 0;
                if (!s->have || (d->kind == ACC_MIN ? c < 0 : c > 0)) {
                    rc = hold(&s->held, &v);
                    s->have = true;
                }
            }
            break;
        case ACC_FIRST:
            if (!s->have) {
                rc = hold(&s->held, &v);
                s->have = true;
            }
            break;
        case ACC_LAST:
            rc = hold(&s->held, &v);
            s->have = true;
            break;
        case ACC_PUSH:
        case ACC_ADD_TO_SET:
            if (x.missing) {
                break;
            }
            if (!s->list_ready) {
                bson_builder_init_max(&s->list, BSON_MAX_DOC_SIZE);
                s->list.is_array[0] = 1;
                s->list_ready = true;
            }
            if (d->kind == ACC_ADD_TO_SET) {
                if (s->set == NULL && (s->set = primary_index_create()) == NULL) {
                    rc = NOSQLITE_ERR_OUT_OF_MEMORY;
                    break;
                }
                buf_clear(&g->key);
                bson_key_append(&g->key, &v);
                if (primary_index_get(s->set, g->key.data, g->key.len, NULL) == NOSQLITE_OK) {
                    break;
                }
                RecordLocation none = {0, 0};
                primary_index_put(s->set, g->key.data, g->key.len, none);
            }
            if (!bson_append_value(&s->list, NULL, &v)) {
                rc = bson_builder_error(&s->list) == NOSQLITE_ERR_DOC_TOO_LARGE
                         ? ns_error(err, NOSQLITE_ERR_DOC_TOO_LARGE, MONGO_BSON_OBJECT_TOO_LARGE,
                                    "$%s used too much memory (16MB limit)", d->kind == ACC_PUSH ? "push" : "addToSet")
                         : NOSQLITE_ERR_OUT_OF_MEMORY;
            }
            g->memory += 16;
            break;
        default:
            break;
    }
    xvalue_free(&x);
    return rc;
}

static int group_push(Stage *st, BsonDoc *doc, NsError *err) {
    GroupState *g = st->state;
    ExprVars vars = {.root = doc->data, .root_len = doc->len, .now_ms = 0};
    XValue idv;
    int rc = expr_eval(g->id, &vars, &idv, err);
    if (rc != NOSQLITE_OK) {
        bson_doc_free(doc);
        return rc;
    }
    BsonValue id = idv.missing ? bson_null() : idv.v;
    buf_clear(&g->key);
    bson_key_append(&g->key, &id);
    RecordLocation where;
    Group *grp = NULL;
    if (primary_index_get(g->map, g->key.data, g->key.len, &where) == NOSQLITE_OK) {
        grp = &g->groups[where.page_id];
    } else {
        if (g->ngroups == g->cap) {
            size_t cap = g->cap ? g->cap * 2 : 16;
            Group *grown = realloc(g->groups, cap * sizeof(Group));
            if (grown == NULL) {
                rc = NOSQLITE_ERR_OUT_OF_MEMORY;
            } else {
                g->groups = grown;
                g->cap = cap;
            }
        }
        if (rc == NOSQLITE_OK) {
            grp = &g->groups[g->ngroups];
            memset(grp, 0, sizeof(*grp));
            grp->acc = calloc(g->nacc + 1, sizeof(AccState));
            rc = grp->acc == NULL ? NOSQLITE_ERR_OUT_OF_MEMORY : hold(&grp->key, &id);
            for (size_t a = 0; rc == NOSQLITE_OK && a < g->nacc; a++) {
                grp->acc[a].num = bson_int32(0);
            }
            if (rc == NOSQLITE_OK) {
                RecordLocation at = {.page_id = (uint32_t)g->ngroups, .slot = 0};
                rc = primary_index_put(g->map, g->key.data, g->key.len, at);
            }
            if (rc == NOSQLITE_OK) {
                g->ngroups++;
                g->memory += grp->key.len + 64;
            } else {
                bson_doc_free(&grp->key);
                free(grp->acc);
            }
        }
    }
    xvalue_free(&idv);
    for (size_t a = 0; rc == NOSQLITE_OK && a < g->nacc; a++) {
        rc = accumulate(g, &grp->acc[a], &g->accs[a], &vars, err);
    }
    bson_doc_free(doc);
    if (rc == NOSQLITE_OK && g->memory > AGG_MEMORY_LIMIT) {
        rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_QUERY_EXCEEDED_MEMORY_LIMIT,
                      "$group exceeded the memory limit of %u bytes", AGG_MEMORY_LIMIT);
    }
    return rc == NOSQLITE_OK || err == NULL || err->code != 0 ? rc : ns_error_from_rc(err, rc);
}

static int group_finish(Stage *st, NsError *err) {
    GroupState *g = st->state;
    int rc = NOSQLITE_OK;
    for (size_t i = 0; rc == NOSQLITE_OK && i < g->ngroups && !downstream_satisfied(st); i++) {
        Group *grp = &g->groups[i];
        BsonBuilder b;
        bson_builder_init(&b);
        BsonValue id = held_value(&grp->key);
        bson_append_value(&b, "_id", &id);
        for (size_t a = 0; a < g->nacc; a++) {
            AccState *s = &grp->acc[a];
            const char *f = g->accs[a].field;
            switch (g->accs[a].kind) {
                case ACC_SUM:
                    bson_append_value(&b, f, &s->num);
                    break;
                case ACC_AVG:
                    if (s->count == 0) {
                        bson_append_null(&b, f);
                    } else {
                        bson_append_double(&b, f, bson_as_double(&s->num) / (double)s->count);
                    }
                    break;
                case ACC_COUNT:
                    if (s->count <= INT32_MAX) {
                        bson_append_int32(&b, f, (int32_t)s->count);
                    } else {
                        bson_append_int64(&b, f, s->count);
                    }
                    break;
                case ACC_PUSH:
                case ACC_ADD_TO_SET:
                    if (s->list_ready) {
                        BsonDoc arr = {0};
                        rc = bson_builder_finish(&s->list, &arr);
                        if (rc == NOSQLITE_OK) {
                            bson_append_array(&b, f, arr.data, arr.len);
                        }
                        bson_doc_free(&arr);
                    } else {
                        bson_begin_array(&b, f);
                        bson_end(&b);
                    }
                    break;
                default: {
                    BsonValue v = held_value(&s->held);
                    bson_append_value(&b, f, &v);
                    break;
                }
            }
        }
        BsonDoc out = {0};
        if (rc == NOSQLITE_OK) {
            rc = bson_builder_finish(&b, &out);
        }
        bson_builder_free(&b);
        rc = rc == NOSQLITE_OK ? emit(st, &out, err) : ns_error_from_rc(err, rc);
    }
    return rc != NOSQLITE_OK ? rc : finish_next(st, err);
}

/* ---- $unwind ------------------------------------------------------------------------------- */

typedef struct UnwindState {
    char *path; /* without the '$' */
    size_t path_len;
    char *index_field;
    bool preserve;
} UnwindState;

static void unwind_destroy(Stage *st) {
    UnwindState *u = st->state;
    if (u != NULL) {
        free(u->path);
        free(u->index_field);
        free(u);
    }
}

static int unwind_create(Stage *st, const BsonValue *spec, NsError *err) {
    BsonValue path = *spec, index, preserve;
    bool has_index = false, has_preserve = false;
    if (spec->type == BSON_TYPE_DOCUMENT) {
        if (!bson_find(spec->v.doc.data, spec->v.doc.len, "path", &path)) {
            return stage_error(err, 28812, "no path specified to $unwind stage%s", "");
        }
        has_index = bson_find(spec->v.doc.data, spec->v.doc.len, "includeArrayIndex", &index);
        has_preserve = bson_find(spec->v.doc.data, spec->v.doc.len, "preserveNullAndEmptyArrays", &preserve);
    } else if (spec->type != BSON_TYPE_STRING) {
        return stage_error(err, 15981, "expected either a string or an object as specification for $unwind stage%s", "");
    }
    if (path.type != BSON_TYPE_STRING || path.v.str.len < 2 || path.v.str.data[0] != '$') {
        return stage_error(err, 28818, "path option to $unwind stage should be prefixed with a '$'%s", "");
    }
    UnwindState *u = calloc(1, sizeof(UnwindState));
    if (u == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    st->state = u;
    u->path_len = path.v.str.len - 1;
    u->path = malloc(u->path_len + 1);
    if (u->path == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    memcpy(u->path, path.v.str.data + 1, u->path_len + 1);
    if (has_index) {
        if (index.type != BSON_TYPE_STRING || index.v.str.len == 0 || index.v.str.data[0] == '$') {
            return stage_error(err, 28822, "includeArrayIndex option to $unwind stage should not be prefixed with a '$'%s", "");
        }
        u->index_field = malloc(index.v.str.len + 1);
        if (u->index_field == NULL) {
            return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        }
        memcpy(u->index_field, index.v.str.data, index.v.str.len + 1);
    }
    if (has_preserve) {
        if (preserve.type != BSON_TYPE_BOOL) {
            return stage_error(err, 28809, "expected a boolean for the preserveNullAndEmptyArrays option to $unwind stage%s", "");
        }
        u->preserve = preserve.v.boolean;
    }
    return NOSQLITE_OK;
}

/* Copy of doc with the (dotted) path replaced by value (removed when value
 * is NULL), plus an optional top-level field. */
static void copy_replacing(BsonBuilder *b, const BsonValue *doc, const char *path, size_t len, const BsonValue *value) {
    const char *dot = memchr(path, '.', len);
    size_t comp = dot != NULL ? (size_t)(dot - path) : len;
    BsonIter it;
    bson_iter_init_value(&it, doc);
    while (bson_iter_next(&it)) {
        if (it.key_len != comp || memcmp(it.key, path, comp) != 0) {
            bson_append_iter(b, &it);
        } else if (dot == NULL) {
            if (value != NULL) {
                bson_append_value_n(b, it.key, it.key_len, value);
            }
        } else if (it.value.type == BSON_TYPE_DOCUMENT) {
            bson_begin_document_n(b, it.key, it.key_len);
            copy_replacing(b, &it.value, dot + 1, len - comp - 1, value);
            bson_end(b);
        } else {
            bson_append_iter(b, &it);
        }
    }
}

static int unwind_emit(Stage *st, const BsonDoc *doc, const BsonValue *value, bool remove, int64_t index,
                       NsError *err) {
    UnwindState *u = st->state;
    BsonBuilder b;
    bson_builder_init(&b);
    BsonValue root = bson_document_value(doc->data, doc->len, false);
    copy_replacing(&b, &root, u->path, u->path_len, remove ? NULL : value);
    if (u->index_field != NULL) {
        if (index < 0) {
            bson_append_null(&b, u->index_field);
        } else {
            bson_append_int64(&b, u->index_field, index);
        }
    }
    BsonDoc out = {0};
    int rc = bson_builder_finish(&b, &out);
    bson_builder_free(&b);
    return rc == NOSQLITE_OK ? emit(st, &out, err) : ns_error_from_rc(err, rc);
}

static int unwind_push(Stage *st, BsonDoc *doc, NsError *err) {
    UnwindState *u = st->state;
    BsonValue v;
    int rc = NOSQLITE_OK;
    bool found = bson_find_path(doc->data, doc->len, u->path, &v);
    if (!found || v.type == BSON_TYPE_NULL || v.type == BSON_TYPE_UNDEFINED ||
        (v.type == BSON_TYPE_ARRAY && bson_is_empty(v.v.doc.data, v.v.doc.len))) {
        if (u->preserve) {
            bool empty_array = found && v.type == BSON_TYPE_ARRAY;
            rc = unwind_emit(st, doc, found ? &v : NULL, empty_array || !found, -1, err);
        }
    } else if (v.type != BSON_TYPE_ARRAY) {
        rc = unwind_emit(st, doc, &v, false, -1, err);
    } else {
        BsonIter it;
        bson_iter_init_value(&it, &v);
        int64_t i = 0;
        while (rc == NOSQLITE_OK && bson_iter_next(&it) && !downstream_satisfied(st)) {
            rc = unwind_emit(st, doc, &it.value, false, i++, err);
        }
    }
    bson_doc_free(doc);
    return rc;
}

/* ---- $replaceRoot / $replaceWith ------------------------------------------------------------ */

static int replace_root_compile(Stage *st, const BsonValue *expr_spec, NsError *err) {
    Expr *e = NULL;
    int rc = expr_compile(expr_spec, &e, err);
    st->state = e;
    return rc;
}

static int replace_root_create(Stage *st, const BsonValue *spec, NsError *err) {
    BsonValue root;
    if (spec->type != BSON_TYPE_DOCUMENT || !bson_find(spec->v.doc.data, spec->v.doc.len, "newRoot", &root)) {
        return stage_error(err, 40231, "no newRoot specified for the $replaceRoot stage%s", "");
    }
    return replace_root_compile(st, &root, err);
}

static int replace_with_create(Stage *st, const BsonValue *spec, NsError *err) {
    return replace_root_compile(st, spec, err);
}

static int replace_root_push(Stage *st, BsonDoc *doc, NsError *err) {
    ExprVars vars = {.root = doc->data, .root_len = doc->len, .now_ms = 0};
    XValue x;
    int rc = expr_eval(st->state, &vars, &x, err);
    if (rc == NOSQLITE_OK) {
        if (x.missing || x.v.type != BSON_TYPE_DOCUMENT) {
            rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 40228,
                          "'replacement document' must evaluate to an object, but resulting value was of type: %s",
                          x.missing ? "missing" : bson_type_name(x.v.type));
        } else {
            BsonDoc out = {0};
            rc = bson_doc_copy(&out, x.v.v.doc.data, x.v.v.doc.len);
            rc = rc == NOSQLITE_OK ? emit(st, &out, err) : ns_error_from_rc(err, rc);
        }
        xvalue_free(&x);
    }
    bson_doc_free(doc);
    return rc;
}

static void expr_state_destroy(Stage *st) {
    expr_free(st->state);
}

/* ---- $sample ---------------------------------------------------------------------------------- */

typedef struct SampleState {
    int64_t size;
    int64_t seen;
    DocList keep;
    uint64_t rng;
} SampleState;

static uint64_t next_random(uint64_t *s) {
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

static int sample_create(Stage *st, const BsonValue *spec, NsError *err) {
    BsonValue size;
    int64_t n;
    if (spec->type != BSON_TYPE_DOCUMENT || !bson_find(spec->v.doc.data, spec->v.doc.len, "size", &size)) {
        return stage_error(err, 28749, "$sample stage must specify a size%s", "");
    }
    if (!positive_integer(&size, &n)) {
        return stage_error(err, 28746, "size argument to $sample must be a number%s", "");
    }
    if (n < 0) {
        return stage_error(err, 28747, "size argument to $sample must not be negative%s", "");
    }
    SampleState *s = calloc(1, sizeof(SampleState));
    if (s == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    s->size = n;
    if (plat_random_bytes(&s->rng, sizeof(s->rng)) != NOSQLITE_OK || s->rng == 0) {
        s->rng = (uint64_t)plat_monotonic_ms() | 1u;
    }
    st->state = s;
    return NOSQLITE_OK;
}

static int sample_push(Stage *st, BsonDoc *doc, NsError *err) {
    SampleState *s = st->state;
    s->seen++;
    if ((int64_t)s->keep.n < s->size) {
        int rc = doclist_add(&s->keep, doc);
        return rc == NOSQLITE_OK ? NOSQLITE_OK : ns_error_from_rc(err, rc);
    }
    uint64_t j = next_random(&s->rng) % (uint64_t)s->seen;
    if ((int64_t)j < s->size) {
        bson_doc_free(&s->keep.docs[j]);
        s->keep.docs[j] = *doc;
        doc->data = NULL;
    } else {
        bson_doc_free(doc);
    }
    return NOSQLITE_OK;
}

static int sample_finish(Stage *st, NsError *err) {
    SampleState *s = st->state;
    for (size_t i = s->keep.n; i > 1; i--) {
        size_t j = (size_t)(next_random(&s->rng) % i);
        BsonDoc t = s->keep.docs[i - 1];
        s->keep.docs[i - 1] = s->keep.docs[j];
        s->keep.docs[j] = t;
    }
    int rc = NOSQLITE_OK;
    for (size_t i = 0; rc == NOSQLITE_OK && i < s->keep.n && !downstream_satisfied(st); i++) {
        rc = emit(st, &s->keep.docs[i], err);
    }
    doclist_free(&s->keep);
    return rc != NOSQLITE_OK ? rc : finish_next(st, err);
}

static void sample_destroy(Stage *st) {
    SampleState *s = st->state;
    if (s != NULL) {
        doclist_free(&s->keep);
        free(s);
    }
}

/* ---- $collStats / $indexStats ------------------------------------------------------------------ */

typedef struct StatsState {
    bool storage, count, latency;
    bool index_stats;
} StatsState;

static int coll_stats_create(Stage *st, const BsonValue *spec, NsError *err) {
    if (spec->type != BSON_TYPE_DOCUMENT) {
        return stage_error(err, 5447000, "$collStats must take a nested object but found a %s", bson_type_name(spec->type));
    }
    StatsState *s = calloc(1, sizeof(StatsState));
    if (s == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    BsonValue v;
    s->storage = bson_find(spec->v.doc.data, spec->v.doc.len, "storageStats", &v);
    s->count = bson_find(spec->v.doc.data, spec->v.doc.len, "count", &v);
    s->latency = bson_find(spec->v.doc.data, spec->v.doc.len, "latencyStats", &v);
    st->state = s;
    return NOSQLITE_OK;
}

static int index_stats_create(Stage *st, const BsonValue *spec, NsError *err) {
    (void)spec;
    StatsState *s = calloc(1, sizeof(StatsState));
    if (s == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    s->index_stats = true;
    st->state = s;
    return NOSQLITE_OK;
}

static int source_push(Stage *st, BsonDoc *doc, NsError *err) {
    (void)st;
    (void)err;
    bson_doc_free(doc);
    return NOSQLITE_OK;
}

static void append_ns(BsonBuilder *b, Collection *c) {
    Buf ns;
    buf_init(&ns);
    buf_printf(&ns, "%s.%s", db_name(collection_db(c)), collection_name(c));
    bson_append_string(b, "ns", buf_cstr(&ns) != NULL ? buf_cstr(&ns) : "");
    buf_free(&ns);
}

static void append_index_entry_spec(BsonBuilder *b, const char *key, const IndexSpec *s) {
    bson_begin_document(b, key);
    bson_append_int32(b, "v", 2);
    bson_append_document(b, "key", s->key.data, s->key.len);
    bson_append_string(b, "name", s->name);
    if (s->unique) {
        bson_append_bool(b, "unique", true);
    }
    if (s->sparse) {
        bson_append_bool(b, "sparse", true);
    }
    bson_end(b);
}

static int stats_finish(Stage *st, NsError *err) {
    StatsState *s = st->state;
    Collection *c = st->p->c;
    const char *host = st->p->host != NULL ? st->p->host : "localhost";
    int64_t now = plat_time_now_ms();
    int rc = NOSQLITE_OK;
    if (c == NULL) {
        if (s->index_stats || s->storage || s->count) {
            return ns_error(err, NOSQLITE_ERR_NOT_FOUND, MONGO_NAMESPACE_NOT_FOUND,
                            "Unable to retrieve statistics: collection not found");
        }
        return finish_next(st, err);
    }
    if (s->index_stats) {
        static const uint8_t id_key[] = {14, 0, 0, 0, 0x10, '_', 'i', 'd', 0, 1, 0, 0, 0, 0};
        size_t n = collection_index_count(c);
        for (size_t i = 0; rc == NOSQLITE_OK && i <= n; i++) {
            IndexSpec id_spec = {.name = "_id_", .key = {.data = (uint8_t *)id_key, .len = sizeof(id_key)}};
            const IndexSpec *spec = i == 0 ? &id_spec : sindex_spec(collection_index_at(c, i - 1));
            BsonBuilder b;
            bson_builder_init(&b);
            bson_append_string(&b, "name", spec->name);
            bson_append_document(&b, "key", spec->key.data, spec->key.len);
            bson_append_string(&b, "host", host);
            bson_begin_document(&b, "accesses");
            bson_append_int64(&b, "ops", 0);
            bson_append_datetime(&b, "since", now);
            bson_end(&b);
            append_index_entry_spec(&b, "spec", spec);
            BsonDoc out = {0};
            rc = bson_builder_finish(&b, &out);
            bson_builder_free(&b);
            rc = rc == NOSQLITE_OK ? emit(st, &out, err) : ns_error_from_rc(err, rc);
        }
        return rc != NOSQLITE_OK ? rc : finish_next(st, err);
    }
    BsonBuilder b;
    bson_builder_init(&b);
    append_ns(&b, c);
    bson_append_string(&b, "host", host);
    bson_append_datetime(&b, "localTime", now);
    if (s->latency) {
        bson_begin_document(&b, "latencyStats");
        const char *kinds[] = {"reads", "writes", "commands", "transactions"};
        for (int i = 0; i < 4; i++) {
            bson_begin_document(&b, kinds[i]);
            bson_append_int64(&b, "latency", 0);
            bson_append_int64(&b, "ops", 0);
            bson_end(&b);
        }
        bson_end(&b);
    }
    uint64_t count = collection_count(c), size = collection_data_size(c), storage = collection_storage_size(c);
    uint64_t index_size = count * 48u;
    for (size_t i = 0; i < collection_index_count(c); i++) {
        index_size += sindex_entry_count(collection_index_at(c, i)) * 64u;
    }
    if (s->storage) {
        bson_begin_document(&b, "storageStats");
        bson_append_int64(&b, "size", (int64_t)size);
        bson_append_int64(&b, "count", (int64_t)count);
        if (count > 0) {
            bson_append_int64(&b, "avgObjSize", (int64_t)(size / count));
        }
        bson_append_int64(&b, "storageSize", (int64_t)storage);
        bson_append_int64(&b, "freeStorageSize", 0);
        bson_append_bool(&b, "capped", false);
        bson_append_int32(&b, "nindexes", (int32_t)(collection_index_count(c) + 1));
        bson_begin_document(&b, "indexDetails");
        bson_end(&b);
        bson_begin_array(&b, "indexBuilds");
        bson_end(&b);
        bson_append_int64(&b, "totalIndexSize", (int64_t)index_size);
        bson_append_int64(&b, "totalSize", (int64_t)(storage + index_size));
        bson_begin_document(&b, "indexSizes");
        bson_append_int64(&b, "_id_", (int64_t)(count * 48u));
        for (size_t i = 0; i < collection_index_count(c); i++) {
            SecondaryIndex *si = collection_index_at(c, i);
            bson_append_int64(&b, sindex_spec(si)->name, (int64_t)(sindex_entry_count(si) * 64u));
        }
        bson_end(&b);
        bson_append_int32(&b, "scaleFactor", 1);
        bson_end(&b);
    }
    if (s->count) {
        bson_append_int64(&b, "count", (int64_t)count);
    }
    BsonDoc out = {0};
    rc = bson_builder_finish(&b, &out);
    bson_builder_free(&b);
    rc = rc == NOSQLITE_OK ? emit(st, &out, err) : ns_error_from_rc(err, rc);
    return rc != NOSQLITE_OK ? rc : finish_next(st, err);
}

/* ---- stage table ------------------------------------------------------------------------------- */

static const StageDef STAGES[] = {
    {"$match", match_create, match_push, stage_finish_plain, match_destroy, false},
    {"$project", project_create, projection_push, stage_finish_plain, projection_destroy, false},
    {"$addFields", add_fields_create, projection_push, stage_finish_plain, projection_destroy, false},
    {"$set", add_fields_create, projection_push, stage_finish_plain, projection_destroy, false},
    {"$unset", unset_create, projection_push, stage_finish_plain, projection_destroy, false},
    {"$sort", sort_create, sort_push, sort_finish, sort_destroy, false},
    {"$limit", limit_create, limit_push, stage_finish_plain, free_state, false},
    {"$skip", skip_create, skip_push, stage_finish_plain, free_state, false},
    {"$count", count_create, count_push, count_finish, count_destroy, false},
    {"$group", group_create, group_push, group_finish, group_destroy, false},
    {"$unwind", unwind_create, unwind_push, stage_finish_plain, unwind_destroy, false},
    {"$replaceRoot", replace_root_create, replace_root_push, stage_finish_plain, expr_state_destroy, false},
    {"$replaceWith", replace_with_create, replace_root_push, stage_finish_plain, expr_state_destroy, false},
    {"$sample", sample_create, sample_push, sample_finish, sample_destroy, false},
    {"$collStats", coll_stats_create, source_push, stats_finish, free_state, true},
    {"$indexStats", index_stats_create, source_push, stats_finish, free_state, true},
};

static const char *const UNSUPPORTED[] = {
    "$lookup", "$facet", "$out", "$merge", "$bucket", "$bucketAuto", "$geoNear", "$graphLookup", "$unionWith",
    "$redact", "$setWindowFields", "$densify", "$fill", "$search", "$searchMeta", "$changeStream", "$currentOp",
    "$listSessions", "$listLocalSessions", "$planCacheStats", "$documents",
};

static const StageDef *find_stage(const char *name) {
    for (size_t i = 0; i < sizeof(STAGES) / sizeof(STAGES[0]); i++) {
        if (strcmp(STAGES[i].name, name) == 0) {
            return &STAGES[i];
        }
    }
    return NULL;
}

/* ---- running ------------------------------------------------------------------------------------ */

typedef struct SourceCtx {
    Pipeline *p;
    NsError *err;
    int rc;
} SourceCtx;

static int source_visitor(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    (void)loc;
    SourceCtx *s = ctx;
    if (s->p->max_satisfied >= 0) {
        return 1;
    }
    BsonDoc copy = {0};
    s->rc = bson_doc_copy(&copy, doc, len);
    if (s->rc != NOSQLITE_OK) {
        ns_error_from_rc(s->err, s->rc);
        return 1;
    }
    Stage *first = &s->p->stages[0];
    s->rc = first->def->push(first, &copy, s->err);
    return s->rc != NOSQLITE_OK || s->p->max_satisfied >= 0;
}

typedef struct AllCtx {
    DocList *l;
    int rc;
} AllCtx;

static int all_visitor(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    (void)loc;
    AllCtx *a = ctx;
    BsonDoc copy = {0};
    a->rc = bson_doc_copy(&copy, doc, len);
    if (a->rc == NOSQLITE_OK) {
        a->rc = doclist_add(a->l, &copy);
    }
    return a->rc != NOSQLITE_OK;
}

/* $sortByCount: expr  ->  {$group: {_id: expr, count: {$sum: 1}}}, {$sort: {count: -1}} */
static int expand_sort_by_count(Pipeline *p, const BsonValue *spec, BsonDoc out[2]) {
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_value(&b, "_id", spec);
    bson_begin_document(&b, "count");
    bson_append_int32(&b, "$sum", 1);
    bson_end(&b);
    int rc = bson_builder_finish(&b, &out[0]);
    if (rc == NOSQLITE_OK) {
        bson_append_int32(&b, "count", -1);
        rc = bson_builder_finish(&b, &out[1]);
    }
    bson_builder_free(&b);
    (void)p;
    return rc;
}

int aggregate_run(Collection *c, const uint8_t *pipeline, size_t len, const AggOptions *opts, DocList *out,
                  NsError *err) {
    if (pipeline == NULL || bson_validate(pipeline, len, BSON_MAX_BUILD_SIZE) != NOSQLITE_OK) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_TYPE_MISMATCH, "'pipeline' option must be specified as an array");
    }
    size_t nstages = bson_count_keys(pipeline, len);
    Pipeline p;
    memset(&p, 0, sizeof(p));
    p.c = c;
    p.host = opts != NULL ? opts->host : NULL;
    p.out = out;
    p.max_satisfied = -1;
    /* Each stage can expand into two ($sortByCount). */
    p.stages = calloc(2 * nstages + 1, sizeof(Stage));
    p.specs = calloc(2 * nstages + 1, sizeof(BsonDoc));
    if (p.stages == NULL || p.specs == NULL) {
        free(p.stages);
        free(p.specs);
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    int rc = NOSQLITE_OK;
    BsonIter it;
    bson_iter_init(&it, pipeline, len);
    while (rc == NOSQLITE_OK && bson_iter_next(&it)) {
        if (it.value.type != BSON_TYPE_DOCUMENT || bson_count_keys(it.value.v.doc.data, it.value.v.doc.len) != 1) {
            rc = stage_error(err, 40323, "A pipeline stage specification object must contain exactly one field.%s", "");
            break;
        }
        BsonIter st;
        bson_iter_init_value(&st, &it.value);
        bson_iter_next(&st);
        const BsonValue *specs[2] = {&st.value, NULL};
        const StageDef *defs[2] = {find_stage(st.key), NULL};
        BsonValue expanded[2];
        if (strcmp(st.key, "$sortByCount") == 0) {
            rc = expand_sort_by_count(&p, &st.value, &p.specs[p.nspecs]);
            if (rc != NOSQLITE_OK) {
                ns_error_from_rc(err, rc);
                break;
            }
            expanded[0] = bson_document_value(p.specs[p.nspecs].data, p.specs[p.nspecs].len, false);
            expanded[1] = bson_document_value(p.specs[p.nspecs + 1].data, p.specs[p.nspecs + 1].len, false);
            p.nspecs += 2;
            specs[0] = &expanded[0];
            specs[1] = &expanded[1];
            defs[0] = find_stage("$group");
            defs[1] = find_stage("$sort");
        }
        if (defs[0] == NULL) {
            bool known = false;
            for (size_t i = 0; i < sizeof(UNSUPPORTED) / sizeof(UNSUPPORTED[0]); i++) {
                known = known || strcmp(UNSUPPORTED[i], st.key) == 0;
            }
            rc = known ? stage_error(err, MONGO_UNRECOGNIZED_PIPELINE_STAGE, "%s is not supported by noSqlite", st.key)
                       : stage_error(err, MONGO_UNRECOGNIZED_PIPELINE_STAGE, "Unrecognized pipeline stage name: '%s'", st.key);
            break;
        }
        for (int k = 0; k < 2 && rc == NOSQLITE_OK && defs[k] != NULL; k++) {
            if (defs[k]->source && p.n > 0) {
                rc = stage_error(err, 40602, "%s is only valid as the first stage in a pipeline", defs[k]->name);
                break;
            }
            Stage *s = &p.stages[p.n];
            s->def = defs[k];
            s->index = (int)p.n;
            s->p = &p;
            p.n++;
            rc = defs[k]->create(s, specs[k], err);
        }
    }
    if (rc == NOSQLITE_OK && p.n == 0 && c != NULL) {
        /* Empty pipeline: every document. */
        AllCtx all = {.l = out, .rc = NOSQLITE_OK};
        rc = collection_for_each(c, NULL, 0, all_visitor, &all, NULL, err);
        if (rc == NOSQLITE_OK && all.rc != NOSQLITE_OK) {
            rc = ns_error_from_rc(err, all.rc);
        }
    }
    if (rc == NOSQLITE_OK && p.n > 0 && !p.stages[0].def->source && c != NULL) {
        const uint8_t *filter = NULL;
        size_t filter_len = 0;
        if (p.stages[0].def->push == match_push) {
            BsonIter first;
            bson_iter_init(&first, pipeline, len);
            bson_iter_next(&first);
            BsonValue spec;
            bson_find(first.value.v.doc.data, first.value.v.doc.len, "$match", &spec);
            filter = spec.v.doc.data;
            filter_len = spec.v.doc.len;
        }
        SourceCtx sc = {.p = &p, .err = err, .rc = NOSQLITE_OK};
        rc = collection_for_each(c, filter, filter_len, source_visitor, &sc, NULL, err);
        if (rc == NOSQLITE_OK) {
            rc = sc.rc;
        }
    }
    if (rc == NOSQLITE_OK && p.n > 0) {
        rc = p.stages[0].def->finish(&p.stages[0], err);
    }
    for (size_t i = 0; i < p.n; i++) {
        if (p.stages[i].def->destroy != NULL) {
            p.stages[i].def->destroy(&p.stages[i]);
        }
    }
    for (size_t i = 0; i < p.nspecs; i++) {
        bson_doc_free(&p.specs[i]);
    }
    free(p.specs);
    free(p.stages);
    if (rc != NOSQLITE_OK) {
        ns_error_from_rc(err, rc);
    }
    return rc;
}
