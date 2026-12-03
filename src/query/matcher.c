#include "matcher.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../errors/storage_error.h"
#include "path.h"
#include "regex.h"

typedef enum { MN_AND, MN_OR, MN_NOR, MN_NOT, MN_PRED } MKind;
typedef enum { CMP_GT, CMP_GTE, CMP_LT, CMP_LTE } CmpOp;

typedef struct MNode MNode;
typedef bool (*Pred)(Matcher *m, const MNode *n, const BsonValue *v, bool from_array);

struct MNode {
    MKind kind;
    MNode **kids;
    size_t nkids, cap;
    /* MN_PRED */
    const char *path;
    size_t path_len;
    Pred pred;
    int path_flags;
    BsonValue arg;
    CmpOp cmp;
    Regex *re;
    Matcher *sub;     /* $elemMatch on documents */
    MNode *value_ops; /* $elemMatch with operators applied to the element */
    BsonValue *list;  /* $in */
    Regex **list_re;
    size_t nlist;
    int64_t n, r; /* $size, $mod */
    uint8_t types[32]; /* $type: bitmap over the 256 type codes */
};

struct Matcher {
    uint8_t *filter;
    size_t len;
    MNode *root;
    bool empty;
    bool failed;
};

/* ---- nodes ------------------------------------------------------------------ */

static void node_free(MNode *n) {
    if (n == NULL) {
        return;
    }
    for (size_t i = 0; i < n->nkids; i++) {
        node_free(n->kids[i]);
    }
    free(n->kids);
    regex_free(n->re);
    matcher_free(n->sub);
    node_free(n->value_ops);
    for (size_t i = 0; i < n->nlist; i++) {
        regex_free(n->list_re[i]);
    }
    free(n->list);
    free(n->list_re);
    free(n);
}

static MNode *node_new(MKind kind) {
    MNode *n = calloc(1, sizeof(MNode));
    if (n != NULL) {
        n->kind = kind;
    }
    return n;
}

static int add_kid(MNode *parent, MNode *kid, NsError *err) {
    if (kid == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    if (parent->nkids == parent->cap) {
        size_t cap = parent->cap ? parent->cap * 2 : 4;
        MNode **grown = realloc(parent->kids, cap * sizeof(MNode *));
        if (grown == NULL) {
            node_free(kid);
            return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        }
        parent->kids = grown;
        parent->cap = cap;
    }
    parent->kids[parent->nkids++] = kid;
    return NOSQLITE_OK;
}

static MNode *pred_node(const char *path, size_t path_len, Pred pred, const BsonValue *arg) {
    MNode *n = node_new(MN_PRED);
    if (n != NULL) {
        n->path = path;
        n->path_len = path_len;
        n->pred = pred;
        if (arg != NULL) {
            n->arg = *arg;
        }
    }
    return n;
}

static MNode *not_node(MNode *kid) {
    if (kid == NULL) {
        return NULL;
    }
    MNode *n = node_new(MN_NOT);
    if (n == NULL || add_kid(n, kid, NULL) != NOSQLITE_OK) {
        free(n);
        node_free(kid);
        return NULL;
    }
    return n;
}

static int bad_value(NsError *err, const char *fmt, const char *arg) {
    return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE, fmt, arg);
}

/* ---- predicates -------------------------------------------------------------- */

static bool is_string(const BsonValue *v) {
    return v->type == BSON_TYPE_STRING || v->type == BSON_TYPE_SYMBOL;
}

static bool regex_matches(Matcher *m, const Regex *re, const BsonValue *v) {
    int r = regex_search(re, v->v.str.data, v->v.str.len);
    if (r == REGEX_TOO_COMPLEX) {
        m->failed = true;
        return false;
    }
    return r == REGEX_MATCH;
}

static bool same_regex(const BsonValue *a, const BsonValue *b) {
    return strcmp(a->v.regex.pattern, b->v.regex.pattern) == 0 && strcmp(a->v.regex.options, b->v.regex.options) == 0;
}

static bool is_nullish(const BsonValue *v) {
    return v == NULL || v->type == BSON_TYPE_NULL || v->type == BSON_TYPE_UNDEFINED;
}

/* Equality with MongoDB's extras: null matches missing, a regex value
 * matches strings. */
static bool equal_to(Matcher *m, const BsonValue *arg, const Regex *re, const BsonValue *v) {
    if (arg->type == BSON_TYPE_NULL) {
        return is_nullish(v);
    }
    if (v == NULL) {
        return false;
    }
    if (re != NULL) {
        if (is_string(v)) {
            return regex_matches(m, re, v);
        }
        return v->type == BSON_TYPE_REGEX && same_regex(v, arg);
    }
    return bson_compare(v, arg) == 0;
}

static bool p_eq(Matcher *m, const MNode *n, const BsonValue *v, bool from_array) {
    (void)from_array;
    return equal_to(m, &n->arg, n->re, v);
}

static bool p_cmp(Matcher *m, const MNode *n, const BsonValue *v, bool from_array) {
    (void)m;
    (void)from_array;
    BsonValue null_value = bson_null();
    if (v == NULL) {
        v = &null_value; /* a missing field compares as null */
    }
    const BsonValue *a = &n->arg;
    if (a->type != BSON_TYPE_MINKEY && a->type != BSON_TYPE_MAXKEY &&
        bson_type_rank(v->type) != bson_type_rank(a->type)) {
        return false; /* type bracketing: 5 is not greater than "a" */
    }
    int c = bson_compare(v, a);
    switch (n->cmp) {
        case CMP_GT: return c > 0;
        case CMP_GTE: return c >= 0;
        case CMP_LT: return c < 0;
        default: return c <= 0;
    }
}

static bool p_in(Matcher *m, const MNode *n, const BsonValue *v, bool from_array) {
    (void)from_array;
    for (size_t i = 0; i < n->nlist; i++) {
        if (equal_to(m, &n->list[i], n->list_re[i], v)) {
            return true;
        }
    }
    return false;
}

static bool p_exists(Matcher *m, const MNode *n, const BsonValue *v, bool from_array) {
    (void)m;
    (void)n;
    (void)from_array;
    return v != NULL;
}

static bool p_type(Matcher *m, const MNode *n, const BsonValue *v, bool from_array) {
    (void)m;
    (void)from_array;
    return v != NULL && ((n->types[v->type >> 3] >> (v->type & 7)) & 1);
}

static bool p_size(Matcher *m, const MNode *n, const BsonValue *v, bool from_array) {
    (void)m;
    (void)from_array;
    return v != NULL && v->type == BSON_TYPE_ARRAY && (int64_t)bson_count_keys(v->v.doc.data, v->v.doc.len) == n->n;
}

static bool p_mod(Matcher *m, const MNode *n, const BsonValue *v, bool from_array) {
    (void)m;
    (void)from_array;
    if (v == NULL || !bson_is_number(v)) {
        return false;
    }
    int64_t x;
    if (v->type == BSON_TYPE_INT32 || v->type == BSON_TYPE_INT64) {
        x = v->type == BSON_TYPE_INT32 ? v->v.i32 : v->v.i64;
    } else {
        double d = bson_as_double(v);
        if (!isfinite(d) || fabs(d) >= 9.2e18) {
            return false;
        }
        x = (int64_t)trunc(d);
    }
    if (n->n == -1) {
        return n->r == 0; /* x % -1 is always 0 and INT64_MIN % -1 traps */
    }
    return x % n->n == n->r;
}

static bool p_regex(Matcher *m, const MNode *n, const BsonValue *v, bool from_array) {
    (void)from_array;
    if (v == NULL) {
        return false;
    }
    if (is_string(v)) {
        return regex_matches(m, n->re, v);
    }
    return v->type == BSON_TYPE_REGEX && n->arg.type == BSON_TYPE_REGEX && same_regex(v, &n->arg);
}

static bool eval_value(Matcher *m, const MNode *n, const BsonValue *v);

static bool p_elem_match(Matcher *m, const MNode *n, const BsonValue *v, bool from_array) {
    (void)from_array;
    if (v == NULL || v->type != BSON_TYPE_ARRAY) {
        return false;
    }
    BsonIter it;
    if (!bson_iter_init_value(&it, v)) {
        return false;
    }
    while (bson_iter_next(&it)) {
        if (n->sub != NULL) {
            if (it.value.type == BSON_TYPE_DOCUMENT) {
                bool ok = matcher_matches(n->sub, it.value.v.doc.data, it.value.v.doc.len);
                m->failed = m->failed || n->sub->failed;
                if (ok) {
                    return true;
                }
            }
        } else if (eval_value(m, n->value_ops, &it.value)) {
            return true;
        }
    }
    return false;
}

/* ---- evaluation ------------------------------------------------------------------- */

typedef struct PredCtx {
    Matcher *m;
    const MNode *n;
} PredCtx;

static bool pred_cb(const BsonValue *v, bool from_array, void *ctx) {
    PredCtx *pc = ctx;
    return pc->n->pred(pc->m, pc->n, v, from_array);
}

static bool eval_doc(Matcher *m, const MNode *n, const BsonValue *doc) {
    switch (n->kind) {
        case MN_AND:
            for (size_t i = 0; i < n->nkids; i++) {
                if (!eval_doc(m, n->kids[i], doc)) {
                    return false;
                }
            }
            return true;
        case MN_OR:
            for (size_t i = 0; i < n->nkids; i++) {
                if (eval_doc(m, n->kids[i], doc)) {
                    return true;
                }
            }
            return false;
        case MN_NOR:
            for (size_t i = 0; i < n->nkids; i++) {
                if (eval_doc(m, n->kids[i], doc)) {
                    return false;
                }
            }
            return true;
        case MN_NOT:
            return !eval_doc(m, n->kids[0], doc);
        case MN_PRED: {
            PredCtx pc = {.m = m, .n = n};
            return path_any_value(doc, n->path, n->path_len, n->path_flags, pred_cb, &pc);
        }
    }
    return false;
}

/* Operators applied straight to one value ($elemMatch on scalars). */
static bool eval_value(Matcher *m, const MNode *n, const BsonValue *v) {
    switch (n->kind) {
        case MN_AND:
            for (size_t i = 0; i < n->nkids; i++) {
                if (!eval_value(m, n->kids[i], v)) {
                    return false;
                }
            }
            return true;
        case MN_OR:
            for (size_t i = 0; i < n->nkids; i++) {
                if (eval_value(m, n->kids[i], v)) {
                    return true;
                }
            }
            return false;
        case MN_NOR:
            for (size_t i = 0; i < n->nkids; i++) {
                if (eval_value(m, n->kids[i], v)) {
                    return false;
                }
            }
            return true;
        case MN_NOT:
            return !eval_value(m, n->kids[0], v);
        case MN_PRED:
            if (v->type == BSON_TYPE_ARRAY && !(n->path_flags & PATH_NO_LEAF_EXPANSION)) {
                BsonIter it;
                if (bson_iter_init_value(&it, v)) {
                    while (bson_iter_next(&it)) {
                        if (n->pred(m, n, &it.value, true)) {
                            return true;
                        }
                    }
                }
            }
            return n->pred(m, n, v, false);
    }
    return false;
}

/* ---- compilation ------------------------------------------------------------------ */

static int compile_doc(MNode *and_node, const BsonValue *doc, int depth, NsError *err);
static int compile_ops(MNode *and_node, const char *path, size_t plen, const BsonValue *obj, int depth,
                       NsError *err);

typedef int (*OpCompile)(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth,
                         NsError *err);

static bool has_operator_keys(const BsonValue *v) {
    if (v->type != BSON_TYPE_DOCUMENT) {
        return false;
    }
    const char *first = bson_first_key(v->v.doc.data, v->v.doc.len);
    return first != NULL && first[0] == '$';
}

static int compile_regex_value(const BsonValue *pattern, const BsonValue *options, Regex **out, NsError *err) {
    const char *pat;
    size_t plen;
    const char *opts = "";
    if (pattern->type == BSON_TYPE_REGEX) {
        pat = pattern->v.regex.pattern;
        plen = strlen(pat);
        opts = pattern->v.regex.options;
        if (options != NULL && opts[0] != '\0') {
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 51075, "options set on both $regex and $options");
        }
    } else if (pattern->type == BSON_TYPE_STRING) {
        pat = pattern->v.str.data;
        plen = pattern->v.str.len;
    } else {
        return bad_value(err, "$regex has to be a string%s", "");
    }
    if (options != NULL) {
        if (options->type != BSON_TYPE_STRING) {
            return bad_value(err, "$options has to be a string%s", "");
        }
        opts = options->v.str.data;
    }
    char msg[160];
    if (regex_compile(pat, plen, opts, out, msg, sizeof(msg)) != 0) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 51091, "Regular expression is invalid: %s", msg);
    }
    return NOSQLITE_OK;
}

static int add_eq(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, NsError *err) {
    MNode *n = pred_node(path, plen, p_eq, arg);
    if (n != NULL && arg->type == BSON_TYPE_REGEX) {
        int rc = compile_regex_value(arg, NULL, &n->re, err);
        if (rc != NOSQLITE_OK) {
            node_free(n);
            return rc;
        }
    }
    return add_kid(and_node, n, err);
}

static int op_eq(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth, NsError *err) {
    (void)depth;
    /* $eq: a regex argument means "the stored value is this regex". */
    return add_kid(and_node, pred_node(path, plen, p_eq, arg), err);
}

static int op_ne(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth, NsError *err) {
    (void)depth;
    if (arg->type == BSON_TYPE_REGEX) {
        return bad_value(err, "Can't have regex as arg to $ne.%s", "");
    }
    return add_kid(and_node, not_node(pred_node(path, plen, p_eq, arg)), err);
}

static int add_cmp(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, CmpOp op, NsError *err) {
    MNode *n = pred_node(path, plen, p_cmp, arg);
    if (n != NULL) {
        n->cmp = op;
    }
    return add_kid(and_node, n, err);
}

static int op_gt(MNode *a, const char *p, size_t l, const BsonValue *v, int d, NsError *e) {
    (void)d;
    return add_cmp(a, p, l, v, CMP_GT, e);
}
static int op_gte(MNode *a, const char *p, size_t l, const BsonValue *v, int d, NsError *e) {
    (void)d;
    return add_cmp(a, p, l, v, CMP_GTE, e);
}
static int op_lt(MNode *a, const char *p, size_t l, const BsonValue *v, int d, NsError *e) {
    (void)d;
    return add_cmp(a, p, l, v, CMP_LT, e);
}
static int op_lte(MNode *a, const char *p, size_t l, const BsonValue *v, int d, NsError *e) {
    (void)d;
    return add_cmp(a, p, l, v, CMP_LTE, e);
}

static MNode *in_node(const char *path, size_t plen, const BsonValue *arg, const char *name, int *rc,
                      NsError *err) {
    if (arg->type != BSON_TYPE_ARRAY) {
        *rc = bad_value(err, "%s needs an array", name);
        return NULL;
    }
    MNode *n = pred_node(path, plen, p_in, NULL);
    if (n == NULL) {
        *rc = ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        return NULL;
    }
    size_t count = bson_count_keys(arg->v.doc.data, arg->v.doc.len);
    n->list = calloc(count + 1, sizeof(BsonValue));
    n->list_re = calloc(count + 1, sizeof(Regex *));
    if (n->list == NULL || n->list_re == NULL) {
        node_free(n);
        *rc = ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        return NULL;
    }
    BsonIter it;
    bson_iter_init_value(&it, arg);
    while (bson_iter_next(&it)) {
        if (has_operator_keys(&it.value)) {
            node_free(n);
            *rc = bad_value(err, "cannot nest $ under %s", name);
            return NULL;
        }
        n->list[n->nlist] = it.value;
        if (it.value.type == BSON_TYPE_REGEX) {
            *rc = compile_regex_value(&it.value, NULL, &n->list_re[n->nlist], err);
            if (*rc != NOSQLITE_OK) {
                n->nlist++;
                node_free(n);
                return NULL;
            }
        }
        n->nlist++;
    }
    *rc = NOSQLITE_OK;
    return n;
}

static int op_in(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth, NsError *err) {
    (void)depth;
    int rc;
    MNode *n = in_node(path, plen, arg, "$in", &rc, err);
    return n == NULL ? rc : add_kid(and_node, n, err);
}

static int op_nin(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth, NsError *err) {
    (void)depth;
    int rc;
    MNode *n = in_node(path, plen, arg, "$nin", &rc, err);
    return n == NULL ? rc : add_kid(and_node, not_node(n), err);
}

static int op_exists(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth,
                     NsError *err) {
    (void)depth;
    MNode *n = pred_node(path, plen, p_exists, NULL);
    return add_kid(and_node, bson_is_truthy(arg) ? n : not_node(n), err);
}

static int add_type_code(MNode *n, const BsonValue *t, NsError *err) {
    int code = -1;
    if (t->type == BSON_TYPE_STRING) {
        if (t->v.str.len == 6 && memcmp(t->v.str.data, "number", 6) == 0) {
            const int numbers[] = {BSON_TYPE_DOUBLE, BSON_TYPE_INT32, BSON_TYPE_INT64, BSON_TYPE_DECIMAL128};
            for (int i = 0; i < 4; i++) {
                n->types[numbers[i] >> 3] |= (uint8_t)(1u << (numbers[i] & 7));
            }
            return NOSQLITE_OK;
        }
        code = bson_type_from_name(t->v.str.data, t->v.str.len);
        if (code < 0) {
            return bad_value(err, "Unknown type name alias: %s", t->v.str.data);
        }
    } else if (bson_is_number(t)) {
        int64_t x;
        if (!bson_as_int64(t, &x) || !(x == -1 || x == 127 || (x >= 1 && x <= 19))) {
            return bad_value(err, "Invalid numerical type code%s", "");
        }
        code = x == -1 ? BSON_TYPE_MINKEY : (int)x;
    } else {
        return bad_value(err, "type must be represented as a number or a string%s", "");
    }
    n->types[code >> 3] |= (uint8_t)(1u << (code & 7));
    return NOSQLITE_OK;
}

static int op_type(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth, NsError *err) {
    (void)depth;
    MNode *n = pred_node(path, plen, p_type, NULL);
    if (n == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    int rc = NOSQLITE_OK;
    if (arg->type == BSON_TYPE_ARRAY) {
        BsonIter it;
        bson_iter_init_value(&it, arg);
        while (rc == NOSQLITE_OK && bson_iter_next(&it)) {
            rc = add_type_code(n, &it.value, err);
        }
    } else {
        rc = add_type_code(n, arg, err);
    }
    if (rc != NOSQLITE_OK) {
        node_free(n);
        return rc;
    }
    return add_kid(and_node, n, err);
}

static int op_size(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth, NsError *err) {
    (void)depth;
    int64_t size;
    if (!bson_is_number(arg) || !bson_as_int64(arg, &size)) {
        return bad_value(err, "$size needs a number%s", "");
    }
    if (size < 0) {
        return bad_value(err, "$size may not be negative%s", "");
    }
    MNode *n = pred_node(path, plen, p_size, NULL);
    if (n != NULL) {
        n->n = size;
        n->path_flags = PATH_NO_LEAF_EXPANSION;
    }
    return add_kid(and_node, n, err);
}

static int op_mod(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth, NsError *err) {
    (void)depth;
    BsonValue d, r;
    int64_t divisor, remainder;
    if (arg->type != BSON_TYPE_ARRAY || bson_count_keys(arg->v.doc.data, arg->v.doc.len) != 2 ||
        !bson_find(arg->v.doc.data, arg->v.doc.len, "0", &d) || !bson_find(arg->v.doc.data, arg->v.doc.len, "1", &r) ||
        !bson_is_number(&d) || !bson_is_number(&r)) {
        return bad_value(err, "malformed mod, needs to be an array of two numbers%s", "");
    }
    divisor = (int64_t)trunc(bson_as_double(&d));
    remainder = (int64_t)trunc(bson_as_double(&r));
    if (divisor == 0) {
        return bad_value(err, "divisor cannot be 0%s", "");
    }
    MNode *n = pred_node(path, plen, p_mod, NULL);
    if (n != NULL) {
        n->n = divisor;
        n->r = remainder;
    }
    return add_kid(and_node, n, err);
}

static int compile_elem_match_node(const char *path, size_t plen, const BsonValue *arg, int depth, MNode **out,
                                   NsError *err) {
    if (arg->type != BSON_TYPE_DOCUMENT) {
        return bad_value(err, "$elemMatch needs an Object%s", "");
    }
    MNode *n = pred_node(path, plen, p_elem_match, NULL);
    if (n == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    n->path_flags = PATH_NO_LEAF_EXPANSION;
    const char *first = bson_first_key(arg->v.doc.data, arg->v.doc.len);
    bool logical = first != NULL && (strcmp(first, "$and") == 0 || strcmp(first, "$or") == 0 ||
                                     strcmp(first, "$nor") == 0);
    int rc;
    if (first != NULL && first[0] == '$' && !logical) {
        n->value_ops = node_new(MN_AND);
        rc = n->value_ops == NULL ? ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY)
                                  : compile_ops(n->value_ops, "", 0, arg, depth + 1, err);
    } else {
        rc = matcher_compile(arg->v.doc.data, arg->v.doc.len, &n->sub, err);
    }
    if (rc != NOSQLITE_OK) {
        node_free(n);
        return rc;
    }
    *out = n;
    return NOSQLITE_OK;
}

static int op_elem_match(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth,
                         NsError *err) {
    MNode *n = NULL;
    int rc = compile_elem_match_node(path, plen, arg, depth, &n, err);
    return rc != NOSQLITE_OK ? rc : add_kid(and_node, n, err);
}

static int op_all(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth, NsError *err) {
    if (arg->type != BSON_TYPE_ARRAY) {
        return bad_value(err, "$all needs an array%s", "");
    }
    if (bson_is_empty(arg->v.doc.data, arg->v.doc.len)) {
        return add_kid(and_node, node_new(MN_OR), err); /* an empty OR never matches */
    }
    BsonIter it;
    bson_iter_init_value(&it, arg);
    while (bson_iter_next(&it)) {
        int rc;
        if (it.value.type == BSON_TYPE_DOCUMENT && has_operator_keys(&it.value)) {
            BsonValue em;
            if (!bson_find(it.value.v.doc.data, it.value.v.doc.len, "$elemMatch", &em)) {
                return bad_value(err, "no $ expressions in $all%s", "");
            }
            MNode *n = NULL;
            rc = compile_elem_match_node(path, plen, &em, depth, &n, err);
            if (rc == NOSQLITE_OK) {
                rc = add_kid(and_node, n, err);
            }
        } else {
            rc = add_eq(and_node, path, plen, &it.value, err);
        }
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    return NOSQLITE_OK;
}

static int op_not(MNode *and_node, const char *path, size_t plen, const BsonValue *arg, int depth, NsError *err) {
    MNode *inner = node_new(MN_AND);
    if (inner == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    int rc;
    if (arg->type == BSON_TYPE_REGEX) {
        MNode *n = pred_node(path, plen, p_regex, arg);
        rc = n == NULL ? ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY) : compile_regex_value(arg, NULL, &n->re, err);
        rc = rc == NOSQLITE_OK ? add_kid(inner, n, err) : (node_free(n), rc);
    } else if (arg->type == BSON_TYPE_DOCUMENT) {
        if (bson_is_empty(arg->v.doc.data, arg->v.doc.len)) {
            node_free(inner);
            return bad_value(err, "$not cannot be empty%s", "");
        }
        if (!has_operator_keys(arg)) {
            node_free(inner);
            return bad_value(err, "$not needs a regex or a document of operators%s", "");
        }
        rc = compile_ops(inner, path, plen, arg, depth + 1, err);
    } else {
        node_free(inner);
        return bad_value(err, "$not needs a regex or a document%s", "");
    }
    if (rc != NOSQLITE_OK) {
        node_free(inner);
        return rc;
    }
    return add_kid(and_node, not_node(inner), err);
}

typedef struct OpDef {
    const char *name;
    OpCompile compile;
} OpDef;

/* Field-level operators. $regex and $options are paired in compile_ops. */
static const OpDef FIELD_OPS[] = {
    {"$eq", op_eq},       {"$ne", op_ne},         {"$gt", op_gt},     {"$gte", op_gte},   {"$lt", op_lt},
    {"$lte", op_lte},     {"$in", op_in},         {"$nin", op_nin},   {"$exists", op_exists},
    {"$type", op_type},   {"$size", op_size},     {"$all", op_all},   {"$elemMatch", op_elem_match},
    {"$not", op_not},     {"$mod", op_mod},
};

static int compile_ops(MNode *and_node, const char *path, size_t plen, const BsonValue *obj, int depth,
                       NsError *err) {
    if (depth > BSON_MAX_DEPTH) {
        return bad_value(err, "query is nested too deeply%s", "");
    }
    BsonValue regex_arg, options;
    bool has_regex = false, has_options = false;
    BsonIter it;
    bson_iter_init_value(&it, obj);
    while (bson_iter_next(&it)) {
        if (strcmp(it.key, "$regex") == 0) {
            regex_arg = it.value;
            has_regex = true;
            continue;
        }
        if (strcmp(it.key, "$options") == 0) {
            options = it.value;
            has_options = true;
            continue;
        }
        const OpDef *op = NULL;
        for (size_t i = 0; i < sizeof(FIELD_OPS) / sizeof(FIELD_OPS[0]); i++) {
            if (strcmp(FIELD_OPS[i].name, it.key) == 0) {
                op = &FIELD_OPS[i];
                break;
            }
        }
        if (op == NULL) {
            return bad_value(err, "unknown operator: %s", it.key);
        }
        int rc = op->compile(and_node, path, plen, &it.value, depth, err);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    if (has_options && !has_regex) {
        return bad_value(err, "$options needs a $regex%s", "");
    }
    if (has_regex) {
        MNode *n = pred_node(path, plen, p_regex, &regex_arg);
        if (n == NULL) {
            return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        }
        int rc = compile_regex_value(&regex_arg, has_options ? &options : NULL, &n->re, err);
        if (rc != NOSQLITE_OK) {
            node_free(n);
            return rc;
        }
        return add_kid(and_node, n, err);
    }
    return NOSQLITE_OK;
}

static bool valid_path(const char *path, size_t len) {
    if (len == 0 || path[0] == '.' || path[len - 1] == '.') {
        return false;
    }
    for (size_t i = 1; i < len; i++) {
        if (path[i] == '.' && path[i - 1] == '.') {
            return false;
        }
    }
    return true;
}

static int compile_logical(MNode *and_node, MKind kind, const char *name, const BsonValue *arg, int depth,
                           NsError *err) {
    if (arg->type != BSON_TYPE_ARRAY || bson_is_empty(arg->v.doc.data, arg->v.doc.len)) {
        return bad_value(err, "%s must be a nonempty array", name);
    }
    MNode *n = node_new(kind);
    if (n == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    BsonIter it;
    bson_iter_init_value(&it, arg);
    while (bson_iter_next(&it)) {
        if (it.value.type != BSON_TYPE_DOCUMENT) {
            node_free(n);
            return bad_value(err, "%s argument's entries must be objects", name);
        }
        MNode *kid = node_new(MN_AND);
        int rc = kid == NULL ? ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY)
                             : compile_doc(kid, &it.value, depth + 1, err);
        if (rc == NOSQLITE_OK) {
            rc = add_kid(n, kid, err);
        } else {
            node_free(kid);
        }
        if (rc != NOSQLITE_OK) {
            node_free(n);
            return rc;
        }
    }
    return add_kid(and_node, n, err);
}

static int compile_doc(MNode *and_node, const BsonValue *doc, int depth, NsError *err) {
    if (depth > BSON_MAX_DEPTH) {
        return bad_value(err, "query is nested too deeply%s", "");
    }
    BsonIter it;
    bson_iter_init_value(&it, doc);
    while (bson_iter_next(&it)) {
        int rc;
        if (it.key[0] == '$') {
            if (strcmp(it.key, "$and") == 0) {
                rc = compile_logical(and_node, MN_AND, "$and", &it.value, depth, err);
            } else if (strcmp(it.key, "$or") == 0) {
                rc = compile_logical(and_node, MN_OR, "$or", &it.value, depth, err);
            } else if (strcmp(it.key, "$nor") == 0) {
                rc = compile_logical(and_node, MN_NOR, "$nor", &it.value, depth, err);
            } else if (strcmp(it.key, "$comment") == 0) {
                rc = NOSQLITE_OK;
            } else if (strcmp(it.key, "$expr") == 0 || strcmp(it.key, "$where") == 0 ||
                       strcmp(it.key, "$text") == 0 || strcmp(it.key, "$jsonSchema") == 0) {
                rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_NOT_IMPLEMENTED, "%s is not supported by noSqlite",
                              it.key);
            } else {
                rc = bad_value(err, "unknown top level operator: %s", it.key);
            }
        } else if (!valid_path(it.key, it.key_len)) {
            rc = bad_value(err, "invalid field path: '%s'", it.key);
        } else if (has_operator_keys(&it.value)) {
            rc = compile_ops(and_node, it.key, it.key_len, &it.value, depth + 1, err);
        } else {
            rc = add_eq(and_node, it.key, it.key_len, &it.value, err);
        }
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    return NOSQLITE_OK;
}

/* ---- public API ------------------------------------------------------------------- */

int matcher_compile(const uint8_t *filter, size_t len, Matcher **out, NsError *err) {
    *out = NULL;
    static const uint8_t empty[5] = {5, 0, 0, 0, 0};
    if (filter == NULL || len == 0) {
        filter = empty;
        len = sizeof(empty);
    }
    if (bson_validate(filter, len, BSON_MAX_BUILD_SIZE) != NOSQLITE_OK) {
        return bad_value(err, "invalid filter document%s", "");
    }
    Matcher *m = calloc(1, sizeof(Matcher));
    if (m == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    m->filter = malloc(len);
    m->root = node_new(MN_AND);
    if (m->filter == NULL || m->root == NULL) {
        matcher_free(m);
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    memcpy(m->filter, filter, len);
    m->len = len;
    BsonValue doc = bson_document_value(m->filter, len, false);
    int rc = compile_doc(m->root, &doc, 1, err);
    if (rc != NOSQLITE_OK) {
        matcher_free(m);
        return rc;
    }
    m->empty = m->root->nkids == 0;
    *out = m;
    return NOSQLITE_OK;
}

bool matcher_matches(Matcher *m, const uint8_t *doc, size_t len) {
    if (m == NULL || m->empty) {
        return true;
    }
    BsonValue root = bson_document_value(doc, len, false);
    return eval_doc(m, m->root, &root);
}

bool matcher_is_empty(const Matcher *m) {
    return m == NULL || m->empty;
}

bool matcher_failed(const Matcher *m, NsError *err) {
    if (m == NULL || !m->failed) {
        return false;
    }
    ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE,
             "$regex: the regular expression is too complex for this input (step limit reached)");
    return true;
}

const uint8_t *matcher_filter(const Matcher *m, size_t *len) {
    if (len != NULL) {
        *len = m != NULL ? m->len : 0;
    }
    return m != NULL ? m->filter : NULL;
}

void matcher_free(Matcher *m) {
    if (m == NULL) {
        return;
    }
    node_free(m->root);
    free(m->filter);
    free(m);
}
