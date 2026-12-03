#include "update.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../errors/storage_error.h"
#include "../platform/platform.h"
#include "expr.h"
#include "matcher.h"
#include "path.h"
#include "sort.h"

/* ======================================================================== */
/* mutable document tree                                                    */
/* ======================================================================== */

typedef struct UNode {
    char *key; /* NULL for array elements */
    BsonValue v; /* scalars; documents and arrays keep only the type here */
    struct UNode **kids;
    size_t n, cap;
} UNode;

static bool is_container(const UNode *n) {
    return n->v.type == BSON_TYPE_DOCUMENT || n->v.type == BSON_TYPE_ARRAY;
}

static void unode_clear_kids(UNode *n) {
    for (size_t i = 0; i < n->n; i++) {
        UNode *k = n->kids[i];
        unode_clear_kids(k);
        free(k->kids);
        free(k->key);
        free(k);
    }
    n->n = 0;
}

static void unode_free(UNode *n) {
    if (n != NULL) {
        unode_clear_kids(n);
        free(n->kids);
        free(n->key);
        free(n);
    }
}

static UNode *unode_new(const char *key, size_t klen) {
    UNode *n = calloc(1, sizeof(UNode));
    if (n == NULL) {
        return NULL;
    }
    if (key != NULL) {
        n->key = malloc(klen + 1);
        if (n->key == NULL) {
            free(n);
            return NULL;
        }
        memcpy(n->key, key, klen);
        n->key[klen] = '\0';
    }
    n->v = bson_null();
    return n;
}

static bool unode_insert(UNode *parent, size_t idx, UNode *kid) {
    if (kid == NULL) {
        return false;
    }
    if (parent->n == parent->cap) {
        size_t cap = parent->cap ? parent->cap * 2 : 8;
        UNode **grown = realloc(parent->kids, cap * sizeof(UNode *));
        if (grown == NULL) {
            unode_free(kid);
            return false;
        }
        parent->kids = grown;
        parent->cap = cap;
    }
    if (idx > parent->n) {
        idx = parent->n;
    }
    memmove(parent->kids + idx + 1, parent->kids + idx, (parent->n - idx) * sizeof(UNode *));
    parent->kids[idx] = kid;
    parent->n++;
    return true;
}

/* Detaches kid idx (not freed). */
static UNode *unode_take(UNode *parent, size_t idx) {
    UNode *k = parent->kids[idx];
    memmove(parent->kids + idx, parent->kids + idx + 1, (parent->n - idx - 1) * sizeof(UNode *));
    parent->n--;
    return k;
}

/* Fills `n` (whose key is already set) from a BSON value. */
static bool fill_from_value(UNode *n, const BsonValue *v) {
    unode_clear_kids(n);
    n->v = *v;
    if (v->type != BSON_TYPE_DOCUMENT && v->type != BSON_TYPE_ARRAY) {
        return true;
    }
    bool is_array = v->type == BSON_TYPE_ARRAY;
    BsonIter it;
    bson_iter_init_value(&it, v);
    while (bson_iter_next(&it)) {
        UNode *k = unode_new(is_array ? NULL : it.key, it.key_len);
        if (k == NULL || !fill_from_value(k, &it.value) || !unode_insert(n, n->n, k)) {
            return false;
        }
    }
    return true;
}

static void to_bson(BsonBuilder *b, const UNode *n, const char *key) {
    if (n->v.type == BSON_TYPE_DOCUMENT || n->v.type == BSON_TYPE_ARRAY) {
        if (n->v.type == BSON_TYPE_DOCUMENT) {
            bson_begin_document(b, key);
        } else {
            bson_begin_array(b, key);
        }
        for (size_t i = 0; i < n->n; i++) {
            to_bson(b, n->kids[i], n->kids[i]->key);
        }
        bson_end(b);
    } else {
        bson_append_value(b, key, &n->v);
    }
}

/* {"v": <node>} so the node can be compared or matched as a BSON value. */
static int node_holder(const UNode *n, BsonDoc *out, BsonValue *v) {
    BsonBuilder b;
    bson_builder_init(&b);
    to_bson(&b, n, "v");
    int rc = bson_builder_finish(&b, out);
    bson_builder_free(&b);
    if (rc == NOSQLITE_OK) {
        bson_find(out->data, out->len, "v", v);
    }
    return rc;
}

/* ======================================================================== */
/* compiled update                                                          */
/* ======================================================================== */

typedef enum {
    U_SET,
    U_UNSET,
    U_INC,
    U_MUL,
    U_MIN,
    U_MAX,
    U_RENAME,
    U_CURRENT_DATE,
    U_SET_ON_INSERT,
    U_PUSH,
    U_ADD_TO_SET,
    U_PULL,
    U_PULL_ALL,
    U_POP
} UOp;

typedef struct UAction {
    UOp op;
    const char *path;
    size_t path_len;
    BsonValue arg;
    const char *to; /* $rename destination */
    size_t to_len;
    bool timestamp; /* $currentDate */
    /* $push / $addToSet */
    BsonValue each;
    bool has_each;
    int64_t position;
    bool has_position;
    int64_t slice;
    bool has_slice;
    SortSpec sort; /* $push $sort with a document */
    int sort_dir;  /* $push $sort with 1/-1 (0 when absent) */
    bool has_sort;
    /* $pull with a condition */
    Matcher *cond;
    bool cond_on_value; /* {$gte: 5}: wrapped as {v: element} */
} UAction;

struct Update {
    uint8_t *spec;
    size_t len;
    bool replacement;
    UAction *acts;
    size_t nacts;
};

typedef struct OpEntry {
    const char *name;
    UOp op;
} OpEntry;

static const OpEntry OP_NAMES[] = {
    {"$set", U_SET},         {"$unset", U_UNSET},           {"$inc", U_INC},       {"$mul", U_MUL},
    {"$min", U_MIN},         {"$max", U_MAX},               {"$rename", U_RENAME}, {"$currentDate", U_CURRENT_DATE},
    {"$setOnInsert", U_SET_ON_INSERT}, {"$push", U_PUSH},   {"$addToSet", U_ADD_TO_SET},
    {"$pull", U_PULL},       {"$pullAll", U_PULL_ALL},      {"$pop", U_POP},
};

void update_free(Update *u) {
    if (u == NULL) {
        return;
    }
    for (size_t i = 0; i < u->nacts; i++) {
        sort_spec_free(&u->acts[i].sort);
        matcher_free(u->acts[i].cond);
    }
    free(u->acts);
    free(u->spec);
    free(u);
}

bool update_is_replacement(const Update *u) {
    return u != NULL && u->replacement;
}

static int fail(NsError *err, int code, const char *fmt, const char *a, const char *b) {
    return ns_error(err, NOSQLITE_ERR_BAD_QUERY, code, fmt, a, b);
}

static int check_path(const char *path, size_t len, NsError *err) {
    if (len == 0) {
        return fail(err, MONGO_EMPTY_FIELD_NAME, "An empty update path is not valid.%s%s", "", "");
    }
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || path[i] == '.') {
            if (i == start) {
                return fail(err, MONGO_EMPTY_FIELD_NAME, "The update path '%s' contains an empty field name, which is not allowed.%s", path, "");
            }
            if (path[start] == '$') {
                return fail(err, MONGO_BAD_VALUE,
                            "The update path '%s' uses a positional operator ($, $[] or $[<id>]), which noSqlite does not support%s",
                            path, "");
            }
            start = i + 1;
        }
    }
    return NOSQLITE_OK;
}

/* a and b conflict when equal or one is a dotted prefix of the other. */
static bool paths_conflict(const char *a, size_t al, const char *b, size_t bl) {
    size_t n = al < bl ? al : bl;
    if (memcmp(a, b, n) != 0) {
        return false;
    }
    if (al == bl) {
        return true;
    }
    return (al > bl ? a[n] : b[n]) == '.';
}

static int parse_push_modifiers(UAction *a, const BsonValue *arg, NsError *err) {
    BsonIter it;
    bson_iter_init_value(&it, arg);
    while (bson_iter_next(&it)) {
        if (strcmp(it.key, "$each") == 0) {
            if (it.value.type != BSON_TYPE_ARRAY) {
                return fail(err, MONGO_BAD_VALUE, "The argument to $each in %s must be an array but it was of type %s",
                            a->op == U_PUSH ? "$push" : "$addToSet", bson_type_name(it.value.type));
            }
            a->each = it.value;
            a->has_each = true;
        } else if (a->op == U_PUSH && strcmp(it.key, "$position") == 0) {
            if (!bson_is_number(&it.value) || !bson_as_int64(&it.value, &a->position)) {
                return fail(err, MONGO_BAD_VALUE, "The value for $position must be an integer value, not %s%s",
                            bson_type_name(it.value.type), "");
            }
            a->has_position = true;
        } else if (a->op == U_PUSH && strcmp(it.key, "$slice") == 0) {
            if (!bson_is_number(&it.value) || !bson_as_int64(&it.value, &a->slice)) {
                return fail(err, MONGO_BAD_VALUE, "The value for $slice must be an integer value but was given type: %s%s",
                            bson_type_name(it.value.type), "");
            }
            a->has_slice = true;
        } else if (a->op == U_PUSH && strcmp(it.key, "$sort") == 0) {
            int64_t dir;
            if (bson_is_number(&it.value) && bson_as_int64(&it.value, &dir) && (dir == 1 || dir == -1)) {
                a->sort_dir = (int)dir;
            } else if (it.value.type == BSON_TYPE_DOCUMENT) {
                int rc = sort_spec_parse(it.value.v.doc.data, it.value.v.doc.len, &a->sort, err);
                if (rc != NOSQLITE_OK) {
                    return rc;
                }
                if (a->sort.n == 0) {
                    return fail(err, MONGO_BAD_VALUE, "The $sort pattern is empty when it should be a set of fields.%s%s", "", "");
                }
            } else {
                return fail(err, MONGO_BAD_VALUE, "The $sort is invalid: use 1/-1 to sort the whole element, or {field:1/-1} to sort embedded fields%s%s", "", "");
            }
            a->has_sort = true;
        } else {
            return fail(err, MONGO_BAD_VALUE, "Unrecognized clause in %s: %s", a->op == U_PUSH ? "$push" : "$addToSet",
                        it.key);
        }
    }
    if (!a->has_each) {
        return fail(err, MONGO_BAD_VALUE, "%s modifiers require $each%s", a->op == U_PUSH ? "$push" : "$addToSet", "");
    }
    return NOSQLITE_OK;
}

static int compile_action(UAction *a, NsError *err) {
    const BsonValue *arg = &a->arg;
    switch (a->op) {
        case U_INC:
        case U_MUL:
            if (!bson_is_number(arg)) {
                return fail(err, MONGO_TYPE_MISMATCH, "Cannot %s with non-numeric argument: {%s: ...}",
                            a->op == U_INC ? "increment" : "multiply", a->path);
            }
            return NOSQLITE_OK;
        case U_RENAME: {
            if (arg->type != BSON_TYPE_STRING || arg->v.str.len == 0) {
                return fail(err, MONGO_BAD_VALUE, "The 'to' field for $rename must be a string: %s%s", a->path, "");
            }
            a->to = arg->v.str.data;
            a->to_len = arg->v.str.len;
            int rc = check_path(a->to, a->to_len, err);
            if (rc != NOSQLITE_OK) {
                return rc;
            }
            if (paths_conflict(a->path, a->path_len, a->to, a->to_len)) {
                return fail(err, MONGO_BAD_VALUE, "The source and target field for $rename must not be on the same path: %s: %s",
                            a->path, a->to);
            }
            return NOSQLITE_OK;
        }
        case U_CURRENT_DATE:
            if (arg->type == BSON_TYPE_BOOL) {
                return NOSQLITE_OK;
            }
            if (arg->type == BSON_TYPE_DOCUMENT) {
                BsonValue t;
                if (bson_find(arg->v.doc.data, arg->v.doc.len, "$type", &t) && t.type == BSON_TYPE_STRING &&
                    bson_count_keys(arg->v.doc.data, arg->v.doc.len) == 1) {
                    if (strcmp(t.v.str.data, "timestamp") == 0) {
                        a->timestamp = true;
                        return NOSQLITE_OK;
                    }
                    if (strcmp(t.v.str.data, "date") == 0) {
                        return NOSQLITE_OK;
                    }
                }
            }
            return fail(err, MONGO_BAD_VALUE,
                        "%s is not valid type for $currentDate. Please use a boolean ('true') or a $type expression "
                        "({$type: 'timestamp/date'}).%s",
                        bson_type_name(arg->type), "");
        case U_POP: {
            int64_t dir;
            if (!bson_is_number(arg) || !bson_as_int64(arg, &dir) || (dir != 1 && dir != -1)) {
                return fail(err, MONGO_FAILED_TO_PARSE, "$pop expects 1 or -1, found: %s%s", bson_type_name(arg->type), "");
            }
            return NOSQLITE_OK;
        }
        case U_PUSH:
        case U_ADD_TO_SET:
            if (arg->type == BSON_TYPE_DOCUMENT) {
                const char *first = bson_first_key(arg->v.doc.data, arg->v.doc.len);
                if (first != NULL && first[0] == '$') {
                    return parse_push_modifiers(a, arg, err);
                }
            }
            return NOSQLITE_OK;
        case U_PULL_ALL:
            if (arg->type != BSON_TYPE_ARRAY) {
                return fail(err, MONGO_BAD_VALUE, "$pullAll requires an array argument but was given a %s%s",
                            bson_type_name(arg->type), "");
            }
            return NOSQLITE_OK;
        case U_PULL:
            if (arg->type == BSON_TYPE_DOCUMENT) {
                const char *first = bson_first_key(arg->v.doc.data, arg->v.doc.len);
                bool logical = first != NULL && (strcmp(first, "$and") == 0 || strcmp(first, "$or") == 0 ||
                                                 strcmp(first, "$nor") == 0);
                if (first != NULL && first[0] == '$' && !logical) {
                    /* Operators on the element value: match {v: element} against {v: <ops>}. */
                    BsonBuilder b;
                    bson_builder_init(&b);
                    bson_append_value(&b, "v", arg);
                    BsonDoc f = {0};
                    int rc = bson_builder_finish(&b, &f);
                    bson_builder_free(&b);
                    if (rc == NOSQLITE_OK) {
                        rc = matcher_compile(f.data, f.len, &a->cond, err);
                    }
                    bson_doc_free(&f);
                    a->cond_on_value = true;
                    return rc;
                }
                return matcher_compile(arg->v.doc.data, arg->v.doc.len, &a->cond, err);
            }
            if (arg->type == BSON_TYPE_REGEX) {
                BsonBuilder b;
                bson_builder_init(&b);
                bson_append_value(&b, "v", arg);
                BsonDoc f = {0};
                int rc = bson_builder_finish(&b, &f);
                bson_builder_free(&b);
                if (rc == NOSQLITE_OK) {
                    rc = matcher_compile(f.data, f.len, &a->cond, err);
                }
                bson_doc_free(&f);
                a->cond_on_value = true;
                return rc;
            }
            return NOSQLITE_OK;
        default:
            return NOSQLITE_OK;
    }
}

int update_compile(const uint8_t *spec, size_t len, Update **out, NsError *err) {
    *out = NULL;
    if (spec == NULL || bson_validate(spec, len, BSON_MAX_BUILD_SIZE) != NOSQLITE_OK) {
        return fail(err, MONGO_FAILED_TO_PARSE, "invalid update document%s%s", "", "");
    }
    Update *u = calloc(1, sizeof(Update));
    if (u == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    u->spec = malloc(len);
    if (u->spec == NULL) {
        free(u);
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    memcpy(u->spec, spec, len);
    u->len = len;

    const char *first = bson_first_key(u->spec, len);
    int rc = NOSQLITE_OK;
    BsonIter it;
    bson_iter_init(&it, u->spec, len);
    if (first == NULL || first[0] != '$') {
        u->replacement = true;
        while (rc == NOSQLITE_OK && bson_iter_next(&it)) {
            if (it.key[0] == '$') {
                rc = fail(err, MONGO_DOLLAR_PREFIXED_FIELD_NAME,
                          "The dollar ($) prefixed field '%s' in '%s' is not allowed in the context of an update's "
                          "replacement document.",
                          it.key, it.key);
            }
        }
        if (rc != NOSQLITE_OK) {
            update_free(u);
            return rc;
        }
        *out = u;
        return NOSQLITE_OK;
    }

    size_t total = 0;
    while (bson_iter_next(&it)) {
        if (it.value.type == BSON_TYPE_DOCUMENT) {
            total += bson_count_keys(it.value.v.doc.data, it.value.v.doc.len);
        }
    }
    u->acts = calloc(total + 1, sizeof(UAction));
    if (u->acts == NULL) {
        update_free(u);
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    bson_iter_init(&it, u->spec, len);
    while (rc == NOSQLITE_OK && bson_iter_next(&it)) {
        const OpEntry *op = NULL;
        for (size_t i = 0; i < sizeof(OP_NAMES) / sizeof(OP_NAMES[0]); i++) {
            if (strcmp(OP_NAMES[i].name, it.key) == 0) {
                op = &OP_NAMES[i];
                break;
            }
        }
        if (op == NULL) {
            rc = fail(err, MONGO_FAILED_TO_PARSE,
                      "Unknown modifier: %s. Expected a valid update modifier or pipeline-style update specified as "
                      "an array%s",
                      it.key, "");
            break;
        }
        if (it.value.type != BSON_TYPE_DOCUMENT) {
            rc = fail(err, MONGO_FAILED_TO_PARSE,
                      "Modifiers operate on fields but we found type %s instead. For example: {$mod: {<field>: ...}} "
                      "not {%s: <value>}",
                      bson_type_name(it.value.type), it.key);
            break;
        }
        BsonIter fields;
        bson_iter_init_value(&fields, &it.value);
        while (rc == NOSQLITE_OK && bson_iter_next(&fields)) {
            UAction *a = &u->acts[u->nacts++];
            a->op = op->op;
            a->path = fields.key;
            a->path_len = fields.key_len;
            a->arg = fields.value;
            rc = check_path(a->path, a->path_len, err);
            if (rc == NOSQLITE_OK) {
                rc = compile_action(a, err);
            }
        }
    }
    /* Conflicts between every pair of touched paths (rename touches two). */
    for (size_t i = 0; rc == NOSQLITE_OK && i < u->nacts; i++) {
        for (size_t j = i + 1; rc == NOSQLITE_OK && j < u->nacts; j++) {
            const UAction *a = &u->acts[i], *b = &u->acts[j];
            const char *ap[2] = {a->path, a->to}, *bp[2] = {b->path, b->to};
            size_t al[2] = {a->path_len, a->to_len}, bl[2] = {b->path_len, b->to_len};
            for (int x = 0; x < 2 && rc == NOSQLITE_OK; x++) {
                for (int y = 0; y < 2 && rc == NOSQLITE_OK; y++) {
                    if (ap[x] != NULL && bp[y] != NULL && paths_conflict(ap[x], al[x], bp[y], bl[y])) {
                        rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_CONFLICTING_UPDATE_OPERATORS,
                                      "Updating the path '%.*s' would create a conflict at '%.*s'", (int)bl[y], bp[y],
                                      (int)(al[x] < bl[y] ? al[x] : bl[y]), ap[x]);
                    }
                }
            }
        }
    }
    if (rc != NOSQLITE_OK) {
        update_free(u);
        return rc;
    }
    *out = u;
    return NOSQLITE_OK;
}

/* ======================================================================== */
/* applying                                                                 */
/* ======================================================================== */

typedef struct Ctx {
    NsError *err;
    int64_t now_ms;
    bool inserting;
    /* Temporary documents that tree nodes point into (from $push $sort);
     * released after the tree is serialized. */
    BsonDoc *keep;
    size_t nkeep, capkeep;
} Ctx;

static bool keep_alive(Ctx *ctx, BsonDoc *d) {
    if (ctx->nkeep == ctx->capkeep) {
        size_t cap = ctx->capkeep ? ctx->capkeep * 2 : 16;
        BsonDoc *grown = realloc(ctx->keep, cap * sizeof(BsonDoc));
        if (grown == NULL) {
            return false;
        }
        ctx->keep = grown;
        ctx->capkeep = cap;
    }
    ctx->keep[ctx->nkeep++] = *d;
    d->data = NULL;
    d->len = 0;
    return true;
}

static size_t next_component(const char *path, size_t len, size_t pos) {
    const char *dot = memchr(path + pos, '.', len - pos);
    return dot != NULL ? (size_t)(dot - path) : len;
}

static UNode *kid_by_key(const UNode *n, const char *key, size_t klen, size_t *idx) {
    for (size_t i = 0; i < n->n; i++) {
        const char *k = n->kids[i]->key;
        if (k != NULL && strlen(k) == klen && memcmp(k, key, klen) == 0) {
            if (idx != NULL) {
                *idx = i;
            }
            return n->kids[i];
        }
    }
    return NULL;
}

/* Existing node at path, or NULL. */
static UNode *lookup(UNode *root, const char *path, size_t len, UNode **parent, size_t *index) {
    UNode *cur = root;
    size_t pos = 0;
    for (;;) {
        size_t end = next_component(path, len, pos);
        UNode *next = NULL;
        size_t idx = 0;
        if (cur->v.type == BSON_TYPE_DOCUMENT) {
            next = kid_by_key(cur, path + pos, end - pos, &idx);
        } else if (cur->v.type == BSON_TYPE_ARRAY) {
            uint32_t i;
            if (path_is_index(path + pos, end - pos, &i) && i < cur->n) {
                next = cur->kids[i];
                idx = i;
            }
        }
        if (next == NULL) {
            return NULL;
        }
        if (end == len) {
            if (parent != NULL) {
                *parent = cur;
            }
            if (index != NULL) {
                *index = idx;
            }
            return next;
        }
        cur = next;
        pos = end + 1;
    }
}

/* Node at path, created (with intermediate documents) when missing. */
static UNode *ensure(UNode *root, const char *path, size_t len, bool *created, Ctx *ctx, int *rc) {
    UNode *cur = root;
    size_t pos = 0;
    *created = false;
    for (;;) {
        size_t end = next_component(path, len, pos);
        const char *comp = path + pos;
        size_t clen = end - pos;
        bool last = end == len;
        UNode *next = NULL;
        if (cur->v.type == BSON_TYPE_DOCUMENT) {
            next = kid_by_key(cur, comp, clen, NULL);
            if (next == NULL) {
                next = unode_new(comp, clen);
                if (next == NULL || !unode_insert(cur, cur->n, next)) {
                    *rc = ns_error_from_rc(ctx->err, NOSQLITE_ERR_OUT_OF_MEMORY);
                    return NULL;
                }
                next->v.type = last ? BSON_TYPE_NULL : BSON_TYPE_DOCUMENT;
                *created = last;
            }
        } else if (cur->v.type == BSON_TYPE_ARRAY) {
            uint32_t i;
            if (!path_is_index(comp, clen, &i)) {
                *rc = ns_error(ctx->err, NOSQLITE_ERR_BAD_QUERY, MONGO_PATH_NOT_VIABLE,
                               "Cannot create field '%.*s' in element {%s: [...]}", (int)clen, comp,
                               cur->key != NULL ? cur->key : "");
                return NULL;
            }
            if (i > 1000000) {
                *rc = ns_error(ctx->err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE, "array index %u is too large", i);
                return NULL;
            }
            while (cur->n <= i) {
                UNode *pad = unode_new(NULL, 0);
                if (pad == NULL || !unode_insert(cur, cur->n, pad)) {
                    *rc = ns_error_from_rc(ctx->err, NOSQLITE_ERR_OUT_OF_MEMORY);
                    return NULL;
                }
                if (cur->n == i + 1) {
                    pad->v.type = last ? BSON_TYPE_NULL : BSON_TYPE_DOCUMENT;
                    *created = last;
                }
            }
            next = cur->kids[i];
        } else {
            *rc = ns_error(ctx->err, NOSQLITE_ERR_BAD_QUERY, MONGO_PATH_NOT_VIABLE,
                           "Cannot create field '%.*s' in element {%s: %s}", (int)clen, comp,
                           cur->key != NULL ? cur->key : "", bson_type_name(cur->v.type));
            return NULL;
        }
        if (last) {
            return next;
        }
        cur = next;
        pos = end + 1;
    }
}

static int set_at(UNode *root, const UAction *a, const BsonValue *v, Ctx *ctx) {
    bool created;
    int rc = NOSQLITE_OK;
    UNode *n = ensure(root, a->path, a->path_len, &created, ctx, &rc);
    if (n == NULL) {
        return rc;
    }
    return fill_from_value(n, v) ? NOSQLITE_OK : ns_error_from_rc(ctx->err, NOSQLITE_ERR_OUT_OF_MEMORY);
}

static int non_array_error(Ctx *ctx, const UAction *a, const UNode *n) {
    return ns_error(ctx->err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE, "The field '%.*s' must be an array but is of type %s",
                    (int)a->path_len, a->path, bson_type_name(n->v.type));
}

/* Comparison of a node with a value (through a temporary BSON copy). */
static int compare_node(const UNode *n, const BsonValue *v, int *out) {
    if (!is_container(n)) {
        *out = bson_compare(&n->v, v);
        return NOSQLITE_OK;
    }
    BsonDoc holder = {0};
    BsonValue nv;
    int rc = node_holder(n, &holder, &nv);
    if (rc == NOSQLITE_OK) {
        *out = bson_compare(&nv, v);
    }
    bson_doc_free(&holder);
    return rc;
}

static int apply_number(UNode *root, const UAction *a, Ctx *ctx) {
    UNode *n = lookup(root, a->path, a->path_len, NULL, NULL);
    if (n == NULL) {
        if (a->op == U_INC) {
            return set_at(root, a, &a->arg, ctx);
        }
        BsonValue zero = a->arg.type == BSON_TYPE_INT32   ? bson_int32(0)
                       : a->arg.type == BSON_TYPE_INT64 ? bson_int64(0)
                                                         : bson_double(0.0);
        return set_at(root, a, &zero, ctx);
    }
    if (!bson_is_number(&n->v)) {
        return ns_error(ctx->err, NOSQLITE_ERR_BAD_QUERY, MONGO_TYPE_MISMATCH,
                        "Cannot apply %s to a value of non-numeric type. The field '%.*s' is of non-numeric type %s",
                        a->op == U_INC ? "$inc" : "$mul", (int)a->path_len, a->path, bson_type_name(n->v.type));
    }
    if (a->op == U_INC) {
        expr_number_add(&n->v, &a->arg);
        return NOSQLITE_OK;
    }
    bool ints = (n->v.type == BSON_TYPE_INT32 || n->v.type == BSON_TYPE_INT64) &&
                (a->arg.type == BSON_TYPE_INT32 || a->arg.type == BSON_TYPE_INT64);
    if (ints) {
        int64_t x = n->v.type == BSON_TYPE_INT32 ? n->v.v.i32 : n->v.v.i64;
        int64_t y = a->arg.type == BSON_TYPE_INT32 ? a->arg.v.i32 : a->arg.v.i64;
        int64_t r;
        if (!__builtin_mul_overflow(x, y, &r)) {
            bool both32 = n->v.type == BSON_TYPE_INT32 && a->arg.type == BSON_TYPE_INT32;
            n->v = both32 && r >= INT32_MIN && r <= INT32_MAX ? bson_int32((int32_t)r) : bson_int64(r);
            return NOSQLITE_OK;
        }
    }
    n->v = bson_double(bson_as_double(&n->v) * bson_as_double(&a->arg));
    return NOSQLITE_OK;
}

static int apply_min_max(UNode *root, const UAction *a, Ctx *ctx) {
    UNode *n = lookup(root, a->path, a->path_len, NULL, NULL);
    if (n == NULL) {
        return set_at(root, a, &a->arg, ctx);
    }
    int c;
    int rc = compare_node(n, &a->arg, &c);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(ctx->err, rc);
    }
    if ((a->op == U_MIN && c > 0) || (a->op == U_MAX && c < 0)) {
        return fill_from_value(n, &a->arg) ? NOSQLITE_OK : ns_error_from_rc(ctx->err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    return NOSQLITE_OK;
}

static int apply_unset(UNode *root, const UAction *a) {
    UNode *parent = NULL;
    size_t idx = 0;
    UNode *n = lookup(root, a->path, a->path_len, &parent, &idx);
    if (n == NULL) {
        return NOSQLITE_OK;
    }
    if (parent->v.type == BSON_TYPE_ARRAY) {
        unode_clear_kids(n);
        n->v = bson_null(); /* array elements become null, as in MongoDB */
    } else {
        unode_free(unode_take(parent, idx));
    }
    return NOSQLITE_OK;
}

static int apply_rename(UNode *root, const UAction *a, Ctx *ctx) {
    UNode *parent = NULL;
    size_t idx = 0;
    UNode *src = lookup(root, a->path, a->path_len, &parent, &idx);
    if (src == NULL) {
        return NOSQLITE_OK;
    }
    if (parent->v.type == BSON_TYPE_ARRAY) {
        return ns_error(ctx->err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE,
                        "The source field cannot be an array element, '%.*s' in doc has an array field", (int)a->path_len,
                        a->path);
    }
    src = unode_take(parent, idx);
    bool created;
    int rc = NOSQLITE_OK;
    UNode *dst = ensure(root, a->to, a->to_len, &created, ctx, &rc);
    if (dst == NULL) {
        unode_free(src);
        return rc;
    }
    /* Move the value and children of src into dst (dst keeps its key). */
    unode_clear_kids(dst);
    free(dst->kids);
    dst->kids = src->kids;
    dst->n = src->n;
    dst->cap = src->cap;
    dst->v = src->v;
    src->kids = NULL;
    src->n = src->cap = 0;
    unode_free(src);
    return NOSQLITE_OK;
}

static int apply_current_date(UNode *root, const UAction *a, Ctx *ctx) {
    BsonValue v;
    if (a->timestamp) {
        static uint32_t counter;
        v.type = BSON_TYPE_TIMESTAMP;
        v.v.ts.seconds = (uint32_t)(ctx->now_ms / 1000);
        v.v.ts.increment = ++counter;
    } else {
        v.type = BSON_TYPE_DATETIME;
        v.v.datetime = ctx->now_ms;
    }
    return set_at(root, a, &v, ctx);
}

/* Existing array at path, or a new empty one. */
static UNode *array_at(UNode *root, const UAction *a, Ctx *ctx, int *rc) {
    UNode *n = lookup(root, a->path, a->path_len, NULL, NULL);
    if (n == NULL) {
        bool created;
        n = ensure(root, a->path, a->path_len, &created, ctx, rc);
        if (n == NULL) {
            return NULL;
        }
        unode_clear_kids(n);
        n->v.type = BSON_TYPE_ARRAY;
        return n;
    }
    if (n->v.type != BSON_TYPE_ARRAY) {
        *rc = non_array_error(ctx, a, n);
        return NULL;
    }
    return n;
}

static int sort_array(UNode *arr, const UAction *a, Ctx *ctx) {
    size_t n = arr->n;
    BsonDoc *docs = calloc(n + 1, sizeof(BsonDoc));
    if (docs == NULL) {
        return ns_error_from_rc(ctx->err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    int rc = NOSQLITE_OK;
    for (size_t i = 0; i < n && rc == NOSQLITE_OK; i++) {
        BsonValue ignored;
        rc = node_holder(arr->kids[i], &docs[i], &ignored);
    }
    SortSpec spec;
    memset(&spec, 0, sizeof(spec));
    SortKey whole = {.path = "v", .len = 1, .dir = a->sort_dir};
    SortKey *keys = NULL;
    if (rc == NOSQLITE_OK) {
        if (a->sort_dir != 0) {
            spec.keys = &whole;
            spec.n = 1;
        } else {
            keys = calloc(a->sort.n, sizeof(SortKey));
            for (size_t i = 0; keys != NULL && i < a->sort.n; i++) {
                keys[i].len = a->sort.keys[i].len + 2;
                keys[i].path = malloc(keys[i].len + 1);
                if (keys[i].path != NULL) {
                    memcpy(keys[i].path, "v.", 2);
                    memcpy(keys[i].path + 2, a->sort.keys[i].path, a->sort.keys[i].len + 1);
                }
                keys[i].dir = a->sort.keys[i].dir;
            }
            spec.keys = keys;
            spec.n = a->sort.n;
        }
        rc = sort_docs(&spec, docs, n);
    }
    if (rc == NOSQLITE_OK) {
        unode_clear_kids(arr);
        for (size_t i = 0; i < n && rc == NOSQLITE_OK; i++) {
            BsonValue v;
            bson_find(docs[i].data, docs[i].len, "v", &v);
            UNode *k = unode_new(NULL, 0);
            if (k == NULL || !fill_from_value(k, &v) || !unode_insert(arr, arr->n, k)) {
                rc = NOSQLITE_ERR_OUT_OF_MEMORY;
            }
        }
    }
    for (size_t i = 0; keys != NULL && i < a->sort.n; i++) {
        free(keys[i].path);
    }
    free(keys);
    /* The rebuilt elements point into the holders: they live until the
     * tree has been serialized. */
    for (size_t i = 0; i < n; i++) {
        if (rc == NOSQLITE_OK && !keep_alive(ctx, &docs[i])) {
            rc = NOSQLITE_ERR_OUT_OF_MEMORY;
        }
        bson_doc_free(&docs[i]);
    }
    free(docs);
    return rc == NOSQLITE_OK ? NOSQLITE_OK : ns_error_from_rc(ctx->err, rc);
}

static int apply_push(UNode *root, const UAction *a, Ctx *ctx) {
    int rc = NOSQLITE_OK;
    UNode *arr = array_at(root, a, ctx, &rc);
    if (arr == NULL) {
        return rc;
    }
    size_t pos = arr->n;
    if (a->has_position) {
        int64_t p = a->position;
        if (p < 0) {
            p += (int64_t)arr->n;
        }
        pos = p < 0 ? 0 : ((size_t)p > arr->n ? arr->n : (size_t)p);
    }
    if (a->has_each) {
        BsonIter it;
        bson_iter_init_value(&it, &a->each);
        while (bson_iter_next(&it)) {
            UNode *k = unode_new(NULL, 0);
            if (k == NULL || !fill_from_value(k, &it.value) || !unode_insert(arr, pos++, k)) {
                return ns_error_from_rc(ctx->err, NOSQLITE_ERR_OUT_OF_MEMORY);
            }
        }
    } else {
        UNode *k = unode_new(NULL, 0);
        if (k == NULL || !fill_from_value(k, &a->arg) || !unode_insert(arr, pos, k)) {
            return ns_error_from_rc(ctx->err, NOSQLITE_ERR_OUT_OF_MEMORY);
        }
    }
    if (a->has_sort) {
        rc = sort_array(arr, a, ctx);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    if (a->has_slice) {
        if (a->slice >= 0) {
            while ((int64_t)arr->n > a->slice) {
                unode_free(unode_take(arr, arr->n - 1));
            }
        } else {
            while ((int64_t)arr->n > -a->slice) {
                unode_free(unode_take(arr, 0));
            }
        }
    }
    return NOSQLITE_OK;
}

static int contains(const UNode *arr, const BsonValue *v, bool *found) {
    *found = false;
    for (size_t i = 0; i < arr->n && !*found; i++) {
        int c;
        int rc = compare_node(arr->kids[i], v, &c);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
        *found = c == 0;
    }
    return NOSQLITE_OK;
}

static int apply_add_to_set(UNode *root, const UAction *a, Ctx *ctx) {
    int rc = NOSQLITE_OK;
    UNode *arr = array_at(root, a, ctx, &rc);
    if (arr == NULL) {
        return rc;
    }
    BsonIter it;
    bool many = a->has_each && bson_iter_init_value(&it, &a->each);
    for (;;) {
        const BsonValue *v;
        if (many) {
            if (!bson_iter_next(&it)) {
                break;
            }
            v = &it.value;
        } else {
            v = &a->arg;
        }
        bool found;
        rc = contains(arr, v, &found);
        if (rc != NOSQLITE_OK) {
            return ns_error_from_rc(ctx->err, rc);
        }
        if (!found) {
            UNode *k = unode_new(NULL, 0);
            if (k == NULL || !fill_from_value(k, v) || !unode_insert(arr, arr->n, k)) {
                return ns_error_from_rc(ctx->err, NOSQLITE_ERR_OUT_OF_MEMORY);
            }
        }
        if (!many) {
            break;
        }
    }
    return NOSQLITE_OK;
}

static int pull_matches(const UAction *a, const UNode *elem, bool *out) {
    *out = false;
    BsonDoc holder = {0};
    BsonValue v;
    int rc = node_holder(elem, &holder, &v);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (a->op == U_PULL_ALL) {
        BsonIter it;
        bson_iter_init_value(&it, &a->arg);
        while (!*out && bson_iter_next(&it)) {
            *out = bson_compare(&it.value, &v) == 0;
        }
    } else if (a->cond == NULL) {
        *out = bson_compare(&a->arg, &v) == 0;
    } else if (a->cond_on_value) {
        *out = matcher_matches(a->cond, holder.data, holder.len);
    } else if (v.type == BSON_TYPE_DOCUMENT) {
        *out = matcher_matches(a->cond, v.v.doc.data, v.v.doc.len);
    }
    bson_doc_free(&holder);
    return NOSQLITE_OK;
}

static int apply_pull(UNode *root, const UAction *a, Ctx *ctx) {
    UNode *arr = lookup(root, a->path, a->path_len, NULL, NULL);
    if (arr == NULL) {
        return NOSQLITE_OK;
    }
    if (arr->v.type != BSON_TYPE_ARRAY) {
        return ns_error(ctx->err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE, "Cannot apply %s to a non-array value",
                        a->op == U_PULL ? "$pull" : "$pullAll");
    }
    for (size_t i = 0; i < arr->n;) {
        bool match;
        int rc = pull_matches(a, arr->kids[i], &match);
        if (rc != NOSQLITE_OK) {
            return ns_error_from_rc(ctx->err, rc);
        }
        if (match) {
            unode_free(unode_take(arr, i));
        } else {
            i++;
        }
    }
    return NOSQLITE_OK;
}

static int apply_pop(UNode *root, const UAction *a, Ctx *ctx) {
    UNode *arr = lookup(root, a->path, a->path_len, NULL, NULL);
    if (arr == NULL) {
        return NOSQLITE_OK;
    }
    if (arr->v.type != BSON_TYPE_ARRAY) {
        return ns_error(ctx->err, NOSQLITE_ERR_BAD_QUERY, MONGO_TYPE_MISMATCH, "Path '%.*s' contains an element of non-array type '%s'",
                        (int)a->path_len, a->path, bson_type_name(arr->v.type));
    }
    if (arr->n > 0) {
        int64_t dir;
        bson_as_int64(&a->arg, &dir);
        unode_free(unode_take(arr, dir > 0 ? arr->n - 1 : 0));
    }
    return NOSQLITE_OK;
}

static int apply_action(UNode *root, const UAction *a, Ctx *ctx) {
    switch (a->op) {
        case U_SET: return set_at(root, a, &a->arg, ctx);
        case U_SET_ON_INSERT: return ctx->inserting ? set_at(root, a, &a->arg, ctx) : NOSQLITE_OK;
        case U_UNSET: return apply_unset(root, a);
        case U_INC:
        case U_MUL: return apply_number(root, a, ctx);
        case U_MIN:
        case U_MAX: return apply_min_max(root, a, ctx);
        case U_RENAME: return apply_rename(root, a, ctx);
        case U_CURRENT_DATE: return apply_current_date(root, a, ctx);
        case U_PUSH: return apply_push(root, a, ctx);
        case U_ADD_TO_SET: return apply_add_to_set(root, a, ctx);
        case U_PULL:
        case U_PULL_ALL: return apply_pull(root, a, ctx);
        case U_POP: return apply_pop(root, a, ctx);
    }
    return NOSQLITE_OK;
}

static int apply_replacement(const Update *u, const uint8_t *doc, size_t len, BsonDoc *out, NsError *err) {
    BsonValue old_id, new_id;
    bool has_old = bson_find(doc, len, "_id", &old_id);
    bool has_new = bson_find(u->spec, u->len, "_id", &new_id);
    if (has_old && has_new && bson_compare(&old_id, &new_id) != 0) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_IMMUTABLE_FIELD,
                        "After applying the update, the (immutable) field '_id' was found to have been altered");
    }
    BsonBuilder b;
    bson_builder_init(&b);
    if (has_old || has_new) {
        bson_append_value(&b, "_id", has_old ? &old_id : &new_id);
    }
    BsonIter it;
    bson_iter_init(&it, u->spec, u->len);
    while (bson_iter_next(&it)) {
        if (!(it.key_len == 3 && memcmp(it.key, "_id", 3) == 0)) {
            bson_append_iter(&b, &it);
        }
    }
    int rc = bson_builder_finish(&b, out);
    bson_builder_free(&b);
    return rc == NOSQLITE_OK ? NOSQLITE_OK : ns_error_from_rc(err, rc);
}

int update_apply(const Update *u, const uint8_t *doc, size_t len, bool inserting, BsonDoc *out, NsError *err) {
    if (u->replacement) {
        return apply_replacement(u, doc, len, out, err);
    }
    UNode *root = unode_new(NULL, 0);
    BsonValue docv = bson_document_value(doc, len, false);
    if (root == NULL || !fill_from_value(root, &docv)) {
        unode_free(root);
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    Ctx ctx = {.err = err, .now_ms = plat_time_now_ms(), .inserting = inserting};
    int rc = NOSQLITE_OK;
    for (size_t i = 0; i < u->nacts && rc == NOSQLITE_OK; i++) {
        rc = apply_action(root, &u->acts[i], &ctx);
    }
    if (rc == NOSQLITE_OK) {
        BsonBuilder b;
        bson_builder_init(&b);
        for (size_t i = 0; i < root->n; i++) {
            to_bson(&b, root->kids[i], root->kids[i]->key);
        }
        rc = bson_builder_finish(&b, out);
        bson_builder_free(&b);
        if (rc != NOSQLITE_OK) {
            ns_error_from_rc(err, rc);
        }
    }
    unode_free(root);
    for (size_t i = 0; i < ctx.nkeep; i++) {
        bson_doc_free(&ctx.keep[i]);
    }
    free(ctx.keep);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    BsonValue old_id, new_id;
    bool has_old = bson_find(doc, len, "_id", &old_id);
    bool has_new = bson_find(out->data, out->len, "_id", &new_id);
    if (has_old && (!has_new || bson_compare(&old_id, &new_id) != 0)) {
        bson_doc_free(out);
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_IMMUTABLE_FIELD,
                        "Performing an update on the path '_id' would modify the immutable field '_id'");
    }
    return NOSQLITE_OK;
}
