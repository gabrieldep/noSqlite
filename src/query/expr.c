#include "expr.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../bson/json.h"
#include "../core/util/buf.h"
#include "../errors/storage_error.h"
#include "../platform/platform.h"

typedef enum { X_LITERAL, X_FIELD, X_VAR, X_OBJECT, X_ARRAY, X_OP } XKind;
typedef enum { VAR_ROOT, VAR_REMOVE, VAR_NOW } VarKind;

typedef struct XOpDef XOpDef;

struct Expr {
    XKind kind;
    BsonDoc literal; /* {"v": value}, owned */
    BsonValue lit;
    char *path; /* X_FIELD: path; X_VAR: suffix after the variable (may be empty) */
    size_t path_len;
    VarKind var;
    char **keys; /* X_OBJECT */
    Expr **kids;
    size_t nkids;
    const XOpDef *op;
};

typedef int (*XEval)(const Expr *e, const ExprVars *vars, XValue *out, NsError *err);

struct XOpDef {
    const char *name;
    XEval eval;
    int min_args, max_args; /* max -1: unlimited */
};

/* ---- values ------------------------------------------------------------------ */

void xvalue_free(XValue *x) {
    if (x != NULL) {
        free(x->own);
        x->own = NULL;
    }
}

static void set_value(XValue *out, BsonValue v) {
    out->v = v;
    out->missing = false;
    out->own = NULL;
}

static void set_missing(XValue *out) {
    memset(out, 0, sizeof(*out));
    out->missing = true;
    out->v.type = BSON_TYPE_UNDEFINED;
}

static int set_string(XValue *out, const char *s, size_t n, NsError *err) {
    char *copy = malloc(n + 1);
    if (copy == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    memcpy(copy, s, n);
    copy[n] = '\0';
    out->own = (uint8_t *)copy;
    out->missing = false;
    out->v = bson_string_n(copy, n);
    return NOSQLITE_OK;
}

static void set_doc(XValue *out, BsonDoc *d, bool is_array) {
    out->own = d->data;
    out->missing = false;
    out->v = bson_document_value(d->data, d->len, is_array);
    d->data = NULL;
    d->len = 0;
}

static bool is_nullish(const XValue *x) {
    return x->missing || x->v.type == BSON_TYPE_NULL || x->v.type == BSON_TYPE_UNDEFINED;
}

static bool truthy(const XValue *x) {
    return !x->missing && bson_is_truthy(&x->v);
}

static int type_error(NsError *err, int code, const char *op, const char *what, const XValue *x) {
    return ns_error(err, NOSQLITE_ERR_BAD_QUERY, code, "%s %s, not %s", op, what,
                    x->missing ? "missing" : bson_type_name(x->v.type));
}

/* ---- numbers ------------------------------------------------------------------- */

static bool is_int(const BsonValue *v) {
    return v->type == BSON_TYPE_INT32 || v->type == BSON_TYPE_INT64;
}

static int64_t int_of(const BsonValue *v) {
    return v->type == BSON_TYPE_INT32 ? v->v.i32 : v->v.i64;
}

static BsonValue int_result(int64_t x, bool both_int32) {
    if (both_int32 && x >= INT32_MIN && x <= INT32_MAX) {
        return bson_int32((int32_t)x);
    }
    return bson_int64(x);
}

bool expr_number_add(BsonValue *acc, const BsonValue *x) {
    if (!bson_is_number(acc) || !bson_is_number(x)) {
        return false;
    }
    if (is_int(acc) && is_int(x)) {
        int64_t r;
        if (!__builtin_add_overflow(int_of(acc), int_of(x), &r)) {
            *acc = int_result(r, acc->type == BSON_TYPE_INT32 && x->type == BSON_TYPE_INT32);
            return true;
        }
    }
    *acc = bson_double(bson_as_double(acc) + bson_as_double(x));
    return true;
}

static void number_mul(BsonValue *acc, const BsonValue *x) {
    if (is_int(acc) && is_int(x)) {
        int64_t r;
        if (!__builtin_mul_overflow(int_of(acc), int_of(x), &r)) {
            *acc = int_result(r, acc->type == BSON_TYPE_INT32 && x->type == BSON_TYPE_INT32);
            return;
        }
    }
    *acc = bson_double(bson_as_double(acc) * bson_as_double(x));
}

static void number_sub(BsonValue *acc, const BsonValue *x) {
    if (is_int(acc) && is_int(x)) {
        int64_t r;
        if (!__builtin_sub_overflow(int_of(acc), int_of(x), &r)) {
            *acc = int_result(r, acc->type == BSON_TYPE_INT32 && x->type == BSON_TYPE_INT32);
            return;
        }
    }
    *acc = bson_double(bson_as_double(acc) - bson_as_double(x));
}

/* ---- evaluation helpers -------------------------------------------------------- */

static int eval_kids(const Expr *e, const ExprVars *vars, XValue *vals, NsError *err) {
    for (size_t i = 0; i < e->nkids; i++) {
        int rc = expr_eval(e->kids[i], vars, &vals[i], err);
        if (rc != NOSQLITE_OK) {
            for (size_t j = 0; j < i; j++) {
                xvalue_free(&vals[j]);
            }
            return rc;
        }
    }
    return NOSQLITE_OK;
}

static void free_vals(XValue *vals, size_t n) {
    for (size_t i = 0; i < n; i++) {
        xvalue_free(&vals[i]);
    }
}

#define MAX_INLINE_ARGS 8

/* Evaluates the arguments into `vals` (inline storage or malloc). */
static XValue *eval_args(const Expr *e, const ExprVars *vars, XValue *inline_vals, int *rc, NsError *err) {
    XValue *vals = e->nkids <= MAX_INLINE_ARGS ? inline_vals : calloc(e->nkids, sizeof(XValue));
    if (vals == NULL) {
        *rc = ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        return NULL;
    }
    *rc = eval_kids(e, vars, vals, err);
    if (*rc != NOSQLITE_OK) {
        if (vals != inline_vals) {
            free(vals);
        }
        return NULL;
    }
    return vals;
}

static void release_args(const Expr *e, XValue *vals, XValue *inline_vals) {
    free_vals(vals, e->nkids);
    if (vals != inline_vals) {
        free(vals);
    }
}

/* Aggregation field paths: arrays are mapped element by element. */
static int eval_path(const BsonValue *cur, const char *path, size_t len, XValue *out, NsError *err) {
    if (len == 0) {
        set_value(out, *cur);
        return NOSQLITE_OK;
    }
    if (cur->type == BSON_TYPE_DOCUMENT) {
        const char *dot = memchr(path, '.', len);
        size_t comp = dot != NULL ? (size_t)(dot - path) : len;
        BsonValue field;
        if (!bson_find_n(cur->v.doc.data, cur->v.doc.len, path, comp, &field)) {
            set_missing(out);
            return NOSQLITE_OK;
        }
        return dot != NULL ? eval_path(&field, dot + 1, len - comp - 1, out, err)
                           : (set_value(out, field), NOSQLITE_OK);
    }
    if (cur->type == BSON_TYPE_ARRAY) {
        BsonBuilder b;
        bson_builder_init(&b);
        b.is_array[0] = 1;
        BsonIter it;
        bson_iter_init_value(&it, cur);
        while (bson_iter_next(&it)) {
            if (it.value.type != BSON_TYPE_DOCUMENT && it.value.type != BSON_TYPE_ARRAY) {
                continue;
            }
            XValue x;
            int rc = eval_path(&it.value, path, len, &x, err);
            if (rc != NOSQLITE_OK) {
                bson_builder_free(&b);
                return rc;
            }
            if (!x.missing) {
                bson_append_value(&b, NULL, &x.v);
            }
            xvalue_free(&x);
        }
        BsonDoc d = {0};
        int rc = bson_builder_finish(&b, &d);
        bson_builder_free(&b);
        if (rc != NOSQLITE_OK) {
            return ns_error_from_rc(err, rc);
        }
        set_doc(out, &d, true);
        return NOSQLITE_OK;
    }
    set_missing(out);
    return NOSQLITE_OK;
}

/* ---- operators ----------------------------------------------------------------- */

static int op_add(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue iv[MAX_INLINE_ARGS];
    int rc;
    XValue *vals = eval_args(e, vars, iv, &rc, err);
    if (vals == NULL) {
        return rc;
    }
    BsonValue sum = bson_int32(0);
    bool has_date = false, has_null = false;
    int64_t date = 0;
    for (size_t i = 0; i < e->nkids && rc == NOSQLITE_OK; i++) {
        const XValue *x = &vals[i];
        if (is_nullish(x)) {
            has_null = true;
        } else if (x->v.type == BSON_TYPE_DATETIME) {
            if (has_date) {
                rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16612, "only one date allowed in an $add expression");
            }
            has_date = true;
            date = x->v.v.datetime;
        } else if (!expr_number_add(&sum, &x->v)) {
            rc = type_error(err, 16554, "$add", "only supports numeric or date types", x);
        }
    }
    release_args(e, vals, iv);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (has_null) {
        set_value(out, bson_null());
    } else if (has_date) {
        BsonValue d;
        d.type = BSON_TYPE_DATETIME;
        d.v.datetime = date + (is_int(&sum) ? int_of(&sum) : (int64_t)llround(bson_as_double(&sum)));
        set_value(out, d);
    } else {
        set_value(out, sum);
    }
    return NOSQLITE_OK;
}

static int op_subtract(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue iv[MAX_INLINE_ARGS];
    int rc;
    XValue *v = eval_args(e, vars, iv, &rc, err);
    if (v == NULL) {
        return rc;
    }
    if (is_nullish(&v[0]) || is_nullish(&v[1])) {
        set_value(out, bson_null());
    } else if (v[0].v.type == BSON_TYPE_DATETIME && v[1].v.type == BSON_TYPE_DATETIME) {
        set_value(out, bson_int64(v[0].v.v.datetime - v[1].v.v.datetime));
    } else if (v[0].v.type == BSON_TYPE_DATETIME && bson_is_number(&v[1].v)) {
        BsonValue d = v[0].v;
        d.v.datetime -= is_int(&v[1].v) ? int_of(&v[1].v) : (int64_t)llround(bson_as_double(&v[1].v));
        set_value(out, d);
    } else if (bson_is_number(&v[0].v) && bson_is_number(&v[1].v)) {
        BsonValue r = v[0].v;
        number_sub(&r, &v[1].v);
        set_value(out, r);
    } else {
        rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16556, "cant $subtract a %s from a %s",
                      bson_type_name(v[1].v.type), bson_type_name(v[0].v.type));
    }
    release_args(e, v, iv);
    return rc;
}

static int op_multiply(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue iv[MAX_INLINE_ARGS];
    int rc;
    XValue *vals = eval_args(e, vars, iv, &rc, err);
    if (vals == NULL) {
        return rc;
    }
    BsonValue prod = bson_int32(1);
    bool has_null = false;
    for (size_t i = 0; i < e->nkids && rc == NOSQLITE_OK; i++) {
        if (is_nullish(&vals[i])) {
            has_null = true;
        } else if (!bson_is_number(&vals[i].v)) {
            rc = type_error(err, 16555, "$multiply", "only supports numeric types", &vals[i]);
        } else {
            number_mul(&prod, &vals[i].v);
        }
    }
    release_args(e, vals, iv);
    if (rc == NOSQLITE_OK) {
        set_value(out, has_null ? bson_null() : prod);
    }
    return rc;
}

static int op_divide(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue iv[MAX_INLINE_ARGS];
    int rc;
    XValue *v = eval_args(e, vars, iv, &rc, err);
    if (v == NULL) {
        return rc;
    }
    if (is_nullish(&v[0]) || is_nullish(&v[1])) {
        set_value(out, bson_null());
    } else if (!bson_is_number(&v[0].v) || !bson_is_number(&v[1].v)) {
        rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16609, "$divide only supports numeric types, not %s and %s",
                      bson_type_name(v[0].v.type), bson_type_name(v[1].v.type));
    } else if (bson_as_double(&v[1].v) == 0.0) {
        rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16608, "can't $divide by zero");
    } else {
        set_value(out, bson_double(bson_as_double(&v[0].v) / bson_as_double(&v[1].v)));
    }
    release_args(e, v, iv);
    return rc;
}

static int op_mod(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue iv[MAX_INLINE_ARGS];
    int rc;
    XValue *v = eval_args(e, vars, iv, &rc, err);
    if (v == NULL) {
        return rc;
    }
    if (is_nullish(&v[0]) || is_nullish(&v[1])) {
        set_value(out, bson_null());
    } else if (!bson_is_number(&v[0].v) || !bson_is_number(&v[1].v)) {
        rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16611, "$mod only supports numeric types");
    } else if (bson_as_double(&v[1].v) == 0.0) {
        rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16610, "can't $mod by zero");
    } else if (is_int(&v[0].v) && is_int(&v[1].v)) {
        int64_t b = int_of(&v[1].v);
        int64_t r = b == -1 ? 0 : int_of(&v[0].v) % b;
        set_value(out, int_result(r, v[0].v.type == BSON_TYPE_INT32 && v[1].v.type == BSON_TYPE_INT32));
    } else {
        set_value(out, bson_double(fmod(bson_as_double(&v[0].v), bson_as_double(&v[1].v))));
    }
    release_args(e, v, iv);
    return rc;
}

static int op_abs(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue x;
    int rc = expr_eval(e->kids[0], vars, &x, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (is_nullish(&x)) {
        set_value(out, bson_null());
    } else if (x.v.type == BSON_TYPE_INT32) {
        set_value(out, x.v.v.i32 == INT32_MIN ? bson_int64(-(int64_t)INT32_MIN) : bson_int32(abs(x.v.v.i32)));
    } else if (x.v.type == BSON_TYPE_INT64) {
        set_value(out, x.v.v.i64 == INT64_MIN ? bson_double(-(double)INT64_MIN)
                                              : bson_int64(x.v.v.i64 < 0 ? -x.v.v.i64 : x.v.v.i64));
    } else if (bson_is_number(&x.v)) {
        set_value(out, bson_double(fabs(bson_as_double(&x.v))));
    } else {
        rc = type_error(err, 28765, "$abs", "only supports numeric types", &x);
    }
    xvalue_free(&x);
    return rc;
}

static int op_concat(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue iv[MAX_INLINE_ARGS];
    int rc;
    XValue *vals = eval_args(e, vars, iv, &rc, err);
    if (vals == NULL) {
        return rc;
    }
    Buf b;
    buf_init(&b);
    bool has_null = false;
    for (size_t i = 0; i < e->nkids && rc == NOSQLITE_OK; i++) {
        if (is_nullish(&vals[i])) {
            has_null = true;
        } else if (vals[i].v.type != BSON_TYPE_STRING) {
            rc = type_error(err, 16702, "$concat", "only supports strings", &vals[i]);
        } else {
            buf_append(&b, vals[i].v.v.str.data, vals[i].v.v.str.len);
        }
    }
    release_args(e, vals, iv);
    if (rc == NOSQLITE_OK) {
        if (has_null) {
            set_value(out, bson_null());
        } else if (b.oom) {
            rc = ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        } else {
            rc = set_string(out, b.len ? (const char *)b.data : "", b.len, err);
        }
    }
    buf_free(&b);
    return rc;
}

static int change_case(const Expr *e, const ExprVars *vars, XValue *out, NsError *err, bool upper) {
    XValue x;
    int rc = expr_eval(e->kids[0], vars, &x, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (is_nullish(&x)) {
        rc = set_string(out, "", 0, err);
    } else if (x.v.type != BSON_TYPE_STRING) {
        rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16007, "can't convert from BSON type %s to String",
                      bson_type_name(x.v.type));
    } else {
        rc = set_string(out, x.v.v.str.data, x.v.v.str.len, err);
        if (rc == NOSQLITE_OK) {
            char *s = (char *)out->own;
            for (size_t i = 0; i < x.v.v.str.len; i++) {
                if (upper && s[i] >= 'a' && s[i] <= 'z') s[i] = (char)(s[i] - 'a' + 'A');
                if (!upper && s[i] >= 'A' && s[i] <= 'Z') s[i] = (char)(s[i] - 'A' + 'a');
            }
        }
    }
    xvalue_free(&x);
    return rc;
}

static int op_to_lower(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    return change_case(e, vars, out, err, false);
}

static int op_to_upper(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    return change_case(e, vars, out, err, true);
}

static int op_cond(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue c;
    int rc = expr_eval(e->kids[0], vars, &c, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    bool t = truthy(&c);
    xvalue_free(&c);
    return expr_eval(e->kids[t ? 1 : 2], vars, out, err);
}

static int op_if_null(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    for (size_t i = 0; i + 1 < e->nkids; i++) {
        int rc = expr_eval(e->kids[i], vars, out, err);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
        if (!is_nullish(out)) {
            return NOSQLITE_OK;
        }
        xvalue_free(out);
    }
    return expr_eval(e->kids[e->nkids - 1], vars, out, err);
}

static int compare_args(const Expr *e, const ExprVars *vars, int *cmp, NsError *err) {
    XValue iv[MAX_INLINE_ARGS];
    int rc;
    XValue *v = eval_args(e, vars, iv, &rc, err);
    if (v == NULL) {
        return rc;
    }
    /* A missing value compares like undefined: below null. */
    *cmp = bson_compare(&v[0].v, &v[1].v);
    release_args(e, v, iv);
    return NOSQLITE_OK;
}

#define CMP_OP(fn, test)                                                              \
    static int fn(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {   \
        int c;                                                                        \
        int rc = compare_args(e, vars, &c, err);                                      \
        if (rc == NOSQLITE_OK) {                                                      \
            set_value(out, bson_bool(test));                                          \
        }                                                                             \
        return rc;                                                                    \
    }

CMP_OP(op_eq, c == 0)
CMP_OP(op_ne, c != 0)
CMP_OP(op_gt, c > 0)
CMP_OP(op_gte, c >= 0)
CMP_OP(op_lt, c < 0)
CMP_OP(op_lte, c <= 0)

static int op_cmp(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    int c;
    int rc = compare_args(e, vars, &c, err);
    if (rc == NOSQLITE_OK) {
        set_value(out, bson_int32(c < 0 ? -1 : (c > 0 ? 1 : 0)));
    }
    return rc;
}

static int op_and_or(const Expr *e, const ExprVars *vars, XValue *out, NsError *err, bool is_and) {
    for (size_t i = 0; i < e->nkids; i++) {
        XValue x;
        int rc = expr_eval(e->kids[i], vars, &x, err);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
        bool t = truthy(&x);
        xvalue_free(&x);
        if (t != is_and) {
            set_value(out, bson_bool(!is_and));
            return NOSQLITE_OK;
        }
    }
    set_value(out, bson_bool(is_and));
    return NOSQLITE_OK;
}

static int op_and(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    return op_and_or(e, vars, out, err, true);
}

static int op_or(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    return op_and_or(e, vars, out, err, false);
}

static int op_not(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue x;
    int rc = expr_eval(e->kids[0], vars, &x, err);
    if (rc == NOSQLITE_OK) {
        set_value(out, bson_bool(!truthy(&x)));
        xvalue_free(&x);
    }
    return rc;
}

static int op_size(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue x;
    int rc = expr_eval(e->kids[0], vars, &x, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (x.missing || x.v.type != BSON_TYPE_ARRAY) {
        rc = type_error(err, 17124, "The argument to $size", "must be an array", &x);
    } else {
        set_value(out, bson_int32((int32_t)bson_count_keys(x.v.v.doc.data, x.v.v.doc.len)));
    }
    xvalue_free(&x);
    return rc;
}

/* Moves an element of an evaluated array into `out` (copying it, since the
 * array storage is released by the caller). */
static int copy_out(const BsonValue *v, XValue *out, NsError *err) {
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_value(&b, "v", v);
    BsonDoc d = {0};
    int rc = bson_builder_finish(&b, &d);
    bson_builder_free(&b);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(err, rc);
    }
    BsonValue inner;
    bson_find(d.data, d.len, "v", &inner);
    out->own = d.data;
    out->missing = false;
    out->v = inner;
    return NOSQLITE_OK;
}

static int op_array_elem_at(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue iv[MAX_INLINE_ARGS];
    int rc;
    XValue *v = eval_args(e, vars, iv, &rc, err);
    if (v == NULL) {
        return rc;
    }
    int64_t idx;
    if (is_nullish(&v[0]) || is_nullish(&v[1])) {
        set_value(out, bson_null());
    } else if (v[0].v.type != BSON_TYPE_ARRAY) {
        rc = type_error(err, 28689, "$arrayElemAt's first argument", "must be an array", &v[0]);
    } else if (!bson_is_number(&v[1].v) || !bson_as_int64(&v[1].v, &idx)) {
        rc = type_error(err, 28690, "$arrayElemAt's second argument", "must be a numeric value", &v[1]);
    } else {
        int64_t n = bson_count_keys(v[0].v.v.doc.data, v[0].v.v.doc.len);
        if (idx < 0) {
            idx += n;
        }
        set_missing(out);
        BsonIter it;
        bson_iter_init_value(&it, &v[0].v);
        for (int64_t i = 0; idx >= 0 && idx < n && bson_iter_next(&it); i++) {
            if (i == idx) {
                rc = copy_out(&it.value, out, err);
                break;
            }
        }
    }
    release_args(e, v, iv);
    return rc;
}

static int op_in(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue iv[MAX_INLINE_ARGS];
    int rc;
    XValue *v = eval_args(e, vars, iv, &rc, err);
    if (v == NULL) {
        return rc;
    }
    if (v[1].missing || v[1].v.type != BSON_TYPE_ARRAY) {
        rc = type_error(err, 40081, "$in", "requires an array as a second argument", &v[1]);
    } else {
        bool found = false;
        BsonIter it;
        bson_iter_init_value(&it, &v[1].v);
        while (!found && bson_iter_next(&it)) {
            found = bson_compare(&it.value, &v[0].v) == 0;
        }
        set_value(out, bson_bool(found));
    }
    release_args(e, v, iv);
    return rc;
}

static int op_type(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue x;
    int rc = expr_eval(e->kids[0], vars, &x, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    const char *name = x.missing ? "missing" : bson_type_name(x.v.type);
    xvalue_free(&x);
    return set_string(out, name, strlen(name), err);
}

/* $sum/$avg/$min/$max as expressions: over the elements of a single array
 * argument, or over the arguments. */
typedef enum { RED_SUM, RED_AVG, RED_MIN, RED_MAX } Reduce;

static int reduce_values(const Expr *e, const ExprVars *vars, XValue *out, NsError *err, Reduce kind) {
    XValue iv[MAX_INLINE_ARGS];
    int rc;
    XValue *vals = eval_args(e, vars, iv, &rc, err);
    if (vals == NULL) {
        return rc;
    }
    BsonValue acc = bson_int32(0);
    size_t count = 0;
    BsonValue best = bson_null();
    bool have_best = false;
    for (size_t i = 0; i < e->nkids; i++) {
        BsonIter it;
        bool single_array = e->nkids == 1 && !vals[i].missing && vals[i].v.type == BSON_TYPE_ARRAY;
        bool more = single_array ? bson_iter_init_value(&it, &vals[i].v) && bson_iter_next(&it) : true;
        while (more) {
            const BsonValue *v = single_array ? &it.value : &vals[i].v;
            bool usable = single_array || !vals[i].missing;
            if (usable && (kind == RED_SUM || kind == RED_AVG) && bson_is_number(v)) {
                expr_number_add(&acc, v);
                count++;
            } else if (usable && (kind == RED_MIN || kind == RED_MAX) && v->type != BSON_TYPE_NULL &&
                       v->type != BSON_TYPE_UNDEFINED) {
                int c = have_best ? bson_compare(v, &best) : 0;
                if (!have_best || (kind == RED_MIN ? c < 0 : c > 0)) {
                    best = *v;
                    have_best = true;
                }
            }
            more = single_array && bson_iter_next(&it);
        }
    }
    if (kind == RED_SUM) {
        set_value(out, acc);
    } else if (kind == RED_AVG) {
        set_value(out, count == 0 ? bson_null() : bson_double(bson_as_double(&acc) / (double)count));
    } else if (!have_best) {
        set_value(out, bson_null());
    } else {
        rc = copy_out(&best, out, err);
    }
    release_args(e, vals, iv);
    return rc;
}

/* ---- type conversion ($toDouble, $toInt, $toLong, $toBool, $toString) ----------------------- */

#define CONVERSION_FAILURE 241

static int conversion_error(NsError *err, const XValue *x, const char *target) {
    return ns_error(err, NOSQLITE_ERR_BAD_QUERY, CONVERSION_FAILURE, "Unsupported conversion from %s to %s in $convert with no onError value",
                    bson_type_name(x->v.type), target);
}

/* Parses a whole string as a number (no trailing characters). */
static bool parse_number_text(const BsonValue *s, bool integer, double *d, int64_t *i) {
    const char *p = s->v.str.data;
    if (s->v.str.len == 0 || strlen(p) != s->v.str.len || p[0] == ' ') {
        return false;
    }
    char *end = NULL;
    if (integer) {
        long long v = strtoll(p, &end, 10);
        *i = v;
        *d = (double)v;
    } else {
        *d = strtod(p, &end);
    }
    return end != NULL && *end == '\0';
}

typedef enum { TO_DOUBLE, TO_INT, TO_LONG } NumTarget;

static int convert_number(const Expr *e, const ExprVars *vars, XValue *out, NsError *err, NumTarget target) {
    static const char *const names[] = {"double", "int", "long"};
    XValue x;
    int rc = expr_eval(e->kids[0], vars, &x, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (is_nullish(&x)) {
        set_value(out, bson_null());
        xvalue_free(&x);
        return NOSQLITE_OK;
    }
    double d = 0.0;
    int64_t i = 0;
    bool integral = false;
    const BsonValue *v = &x.v;
    switch (v->type) {
        case BSON_TYPE_INT32:
        case BSON_TYPE_INT64:
            i = int_of(v);
            d = (double)i;
            integral = true;
            break;
        case BSON_TYPE_DOUBLE:
        case BSON_TYPE_DECIMAL128:
            d = bson_as_double(v);
            break;
        case BSON_TYPE_BOOL:
            i = v->v.boolean ? 1 : 0;
            d = (double)i;
            integral = true;
            break;
        case BSON_TYPE_DATETIME:
            if (target == TO_INT) {
                rc = conversion_error(err, &x, names[target]);
            }
            i = v->v.datetime;
            d = (double)i;
            integral = true;
            break;
        case BSON_TYPE_STRING:
            if (!parse_number_text(v, target != TO_DOUBLE, &d, &i)) {
                rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, CONVERSION_FAILURE,
                              "Failed to parse number '%s' in $convert with no onError value", v->v.str.data);
            }
            integral = target != TO_DOUBLE;
            break;
        default:
            rc = conversion_error(err, &x, names[target]);
            break;
    }
    xvalue_free(&x);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (target == TO_DOUBLE) {
        set_value(out, bson_double(d));
        return NOSQLITE_OK;
    }
    if (!integral) {
        if (isnan(d) || isinf(d) || d >= 9.2233720368547758e18 || d < -9.2233720368547758e18) {
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, CONVERSION_FAILURE,
                            "Conversion would overflow target type in $convert with no onError value");
        }
        i = (int64_t)d; /* truncation, as mongod */
    }
    if (target == TO_INT) {
        if (i < INT32_MIN || i > INT32_MAX) {
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, CONVERSION_FAILURE,
                            "Conversion would overflow target type in $convert with no onError value");
        }
        set_value(out, bson_int32((int32_t)i));
    } else {
        set_value(out, bson_int64(i));
    }
    return NOSQLITE_OK;
}

static int op_to_double(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    return convert_number(e, vars, out, err, TO_DOUBLE);
}
static int op_to_int(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    return convert_number(e, vars, out, err, TO_INT);
}
static int op_to_long(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    return convert_number(e, vars, out, err, TO_LONG);
}

static int op_to_bool(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue x;
    int rc = expr_eval(e->kids[0], vars, &x, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (is_nullish(&x)) {
        set_value(out, bson_null());
    } else if (bson_is_number(&x.v) || x.v.type == BSON_TYPE_BOOL) {
        set_value(out, bson_bool(bson_is_truthy(&x.v)));
    } else {
        set_value(out, bson_bool(true)); /* strings, dates, ObjectIds, documents, ... */
    }
    xvalue_free(&x);
    return NOSQLITE_OK;
}

static int op_to_string(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue x;
    int rc = expr_eval(e->kids[0], vars, &x, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    char text[64];
    const BsonValue *v = &x.v;
    if (is_nullish(&x)) {
        set_value(out, bson_null());
    } else if (v->type == BSON_TYPE_STRING) {
        rc = set_string(out, v->v.str.data, v->v.str.len, err);
    } else if (v->type == BSON_TYPE_INT32 || v->type == BSON_TYPE_INT64) {
        snprintf(text, sizeof(text), "%lld", (long long)int_of(v));
        rc = set_string(out, text, strlen(text), err);
    } else if (v->type == BSON_TYPE_DOUBLE) {
        double d = v->v.dbl;
        if (isnan(d) || isinf(d)) {
            snprintf(text, sizeof(text), "%s", isnan(d) ? "NaN" : d > 0 ? "Infinity" : "-Infinity");
        } else {
            Buf b;
            buf_init(&b);
            bson_value_to_json(&b, v, 0);
            snprintf(text, sizeof(text), "%s", buf_cstr(&b) != NULL ? buf_cstr(&b) : "");
            buf_free(&b);
        }
        rc = set_string(out, text, strlen(text), err);
    } else if (v->type == BSON_TYPE_DECIMAL128) {
        char dec[BSON_DEC128_STRING];
        bson_dec128_to_string(v->v.dec128, dec);
        rc = set_string(out, dec, strlen(dec), err);
    } else if (v->type == BSON_TYPE_BOOL) {
        rc = set_string(out, v->v.boolean ? "true" : "false", v->v.boolean ? 4 : 5, err);
    } else if (v->type == BSON_TYPE_OID) {
        bson_oid_to_hex(v->v.oid, text);
        rc = set_string(out, text, 24, err);
    } else if (v->type == BSON_TYPE_DATETIME) {
        char date[40];
        json_format_date(v->v.datetime, date);
        rc = set_string(out, date, strlen(date), err);
    } else {
        rc = conversion_error(err, &x, "string");
    }
    xvalue_free(&x);
    return rc;
}

/* ---- documents as values ($objectToArray, $arrayToObject, $bsonSize) ------------------------ */

static int op_object_to_array(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue x;
    int rc = expr_eval(e->kids[0], vars, &x, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (is_nullish(&x)) {
        set_value(out, bson_null());
    } else if (x.v.type != BSON_TYPE_DOCUMENT) {
        rc = type_error(err, 40390, "$objectToArray", "requires a document input", &x);
    } else {
        BsonBuilder b;
        bson_builder_init(&b);
        b.is_array[0] = 1;
        BsonIter it;
        bson_iter_init_value(&it, &x.v);
        while (bson_iter_next(&it)) {
            bson_begin_document(&b, NULL);
            bson_append_string_n(&b, "k", it.key, it.key_len);
            bson_append_value(&b, "v", &it.value);
            bson_end(&b);
        }
        BsonDoc d = {0};
        rc = bson_builder_finish(&b, &d);
        bson_builder_free(&b);
        if (rc == NOSQLITE_OK) {
            set_doc(out, &d, true);
        } else {
            rc = ns_error_from_rc(err, rc);
        }
    }
    xvalue_free(&x);
    return rc;
}

static int op_array_to_object(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue x;
    int rc = expr_eval(e->kids[0], vars, &x, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (is_nullish(&x)) {
        set_value(out, bson_null());
        xvalue_free(&x);
        return NOSQLITE_OK;
    }
    if (x.v.type != BSON_TYPE_ARRAY) {
        rc = type_error(err, 40386, "$arrayToObject", "requires an array input", &x);
        xvalue_free(&x);
        return rc;
    }
    BsonBuilder b;
    bson_builder_init(&b);
    BsonIter it;
    bson_iter_init_value(&it, &x.v);
    while (rc == NOSQLITE_OK && bson_iter_next(&it)) {
        BsonValue k, v;
        bool ok = false;
        if (it.value.type == BSON_TYPE_DOCUMENT) { /* {k: ..., v: ...} */
            ok = bson_count_keys(it.value.v.doc.data, it.value.v.doc.len) == 2 &&
                 bson_find(it.value.v.doc.data, it.value.v.doc.len, "k", &k) &&
                 bson_find(it.value.v.doc.data, it.value.v.doc.len, "v", &v);
        } else if (it.value.type == BSON_TYPE_ARRAY) { /* [key, value] */
            ok = bson_count_keys(it.value.v.doc.data, it.value.v.doc.len) == 2 &&
                 bson_find(it.value.v.doc.data, it.value.v.doc.len, "0", &k) &&
                 bson_find(it.value.v.doc.data, it.value.v.doc.len, "1", &v);
        }
        if (!ok || k.type != BSON_TYPE_STRING) {
            rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 40392,
                          "$arrayToObject requires an array of {k: <string>, v: <value>} documents or [key, value] pairs");
        } else if (memchr(k.v.str.data, 0, k.v.str.len) != NULL) {
            rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 4940400, "Key field cannot contain an embedded null byte");
        } else {
            bson_append_value_n(&b, k.v.str.data, k.v.str.len, &v);
        }
    }
    BsonDoc d = {0};
    if (rc == NOSQLITE_OK) {
        rc = bson_builder_finish(&b, &d);
        if (rc == NOSQLITE_OK) {
            set_doc(out, &d, false);
        } else {
            rc = ns_error_from_rc(err, rc);
        }
    }
    bson_builder_free(&b);
    xvalue_free(&x);
    return rc;
}

static int op_bson_size(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    XValue x;
    int rc = expr_eval(e->kids[0], vars, &x, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (is_nullish(&x)) {
        set_value(out, bson_null());
    } else if (x.v.type != BSON_TYPE_DOCUMENT) {
        rc = type_error(err, 31393, "$bsonSize", "requires a document input", &x);
    } else {
        set_value(out, bson_int32((int32_t)x.v.v.doc.len));
    }
    xvalue_free(&x);
    return rc;
}

static int op_sum(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    return reduce_values(e, vars, out, err, RED_SUM);
}
static int op_avg(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    return reduce_values(e, vars, out, err, RED_AVG);
}
static int op_min(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    return reduce_values(e, vars, out, err, RED_MIN);
}
static int op_max(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    return reduce_values(e, vars, out, err, RED_MAX);
}

static const XOpDef OPS[] = {
    {"$add", op_add, 0, -1},           {"$subtract", op_subtract, 2, 2}, {"$multiply", op_multiply, 0, -1},
    {"$divide", op_divide, 2, 2},      {"$mod", op_mod, 2, 2},           {"$abs", op_abs, 1, 1},
    {"$concat", op_concat, 0, -1},     {"$toLower", op_to_lower, 1, 1},  {"$toUpper", op_to_upper, 1, 1},
    {"$cond", op_cond, 3, 3},          {"$ifNull", op_if_null, 2, -1},   {"$eq", op_eq, 2, 2},
    {"$ne", op_ne, 2, 2},              {"$gt", op_gt, 2, 2},             {"$gte", op_gte, 2, 2},
    {"$lt", op_lt, 2, 2},              {"$lte", op_lte, 2, 2},           {"$cmp", op_cmp, 2, 2},
    {"$and", op_and, 0, -1},           {"$or", op_or, 0, -1},            {"$not", op_not, 1, 1},
    {"$size", op_size, 1, 1},          {"$arrayElemAt", op_array_elem_at, 2, 2},
    {"$in", op_in, 2, 2},              {"$type", op_type, 1, 1},         {"$sum", op_sum, 1, -1},
    {"$avg", op_avg, 1, -1},           {"$min", op_min, 1, -1},          {"$max", op_max, 1, -1},
    {"$toDouble", op_to_double, 1, 1}, {"$toInt", op_to_int, 1, 1},      {"$toLong", op_to_long, 1, 1},
    {"$toBool", op_to_bool, 1, 1},     {"$toString", op_to_string, 1, 1},
    {"$objectToArray", op_object_to_array, 1, 1},                        {"$arrayToObject", op_array_to_object, 1, 1},
    {"$bsonSize", op_bson_size, 1, 1},
};

/* ---- compilation ------------------------------------------------------------- */

void expr_free(Expr *e) {
    if (e == NULL) {
        return;
    }
    bson_doc_free(&e->literal);
    free(e->path);
    for (size_t i = 0; i < e->nkids; i++) {
        expr_free(e->kids[i]);
        if (e->keys != NULL) {
            free(e->keys[i]);
        }
    }
    free(e->kids);
    free(e->keys);
    free(e);
}

static int literal(const BsonValue *v, Expr *e, NsError *err) {
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_value(&b, "v", v);
    int rc = bson_builder_finish(&b, &e->literal);
    bson_builder_free(&b);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(err, rc);
    }
    e->kind = X_LITERAL;
    bson_find(e->literal.data, e->literal.len, "v", &e->lit);
    return NOSQLITE_OK;
}

static int copy_path(Expr *e, const char *p, size_t n, NsError *err) {
    for (size_t i = 0, start = 0; i <= n; i++) {
        if (i == n || p[i] == '.') {
            if (i == start) {
                return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 15998, "FieldPath field names may not be empty strings.");
            }
            if (p[start] == '$') {
                return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16410,
                                "FieldPath field names may not start with '$'.");
            }
            start = i + 1;
        }
    }
    e->path = malloc(n + 1);
    if (e->path == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    memcpy(e->path, p, n);
    e->path[n] = '\0';
    e->path_len = n;
    return NOSQLITE_OK;
}

static int compile_rec(const BsonValue *spec, Expr **out, int depth, NsError *err);

static int add_kid(Expr *e, const BsonValue *spec, const char *key, int depth, NsError *err) {
    Expr **kids = realloc(e->kids, (e->nkids + 1) * sizeof(Expr *));
    if (kids == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    e->kids = kids;
    if (key != NULL) {
        char **keys = realloc(e->keys, (e->nkids + 1) * sizeof(char *));
        if (keys == NULL) {
            return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        }
        e->keys = keys;
        size_t n = strlen(key) + 1;
        e->keys[e->nkids] = malloc(n);
        if (e->keys[e->nkids] == NULL) {
            return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        }
        memcpy(e->keys[e->nkids], key, n);
    }
    e->kids[e->nkids] = NULL;
    int rc = compile_rec(spec, &e->kids[e->nkids], depth + 1, err);
    e->nkids++; /* counted even on failure so expr_free releases the key */
    return rc;
}

static int compile_operator(Expr *e, const BsonIter *it, int depth, NsError *err) {
    if (strcmp(it->key, "$literal") == 0) {
        return literal(&it->value, e, err);
    }
    const XOpDef *op = NULL;
    for (size_t i = 0; i < sizeof(OPS) / sizeof(OPS[0]); i++) {
        if (strcmp(OPS[i].name, it->key) == 0) {
            op = &OPS[i];
            break;
        }
    }
    if (op == NULL) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 168, "Unrecognized expression '%s'", it->key);
    }
    e->kind = X_OP;
    e->op = op;
    int rc = NOSQLITE_OK;
    if (strcmp(op->name, "$cond") == 0 && it->value.type == BSON_TYPE_DOCUMENT) {
        const char *names[3] = {"if", "then", "else"};
        for (int i = 0; i < 3 && rc == NOSQLITE_OK; i++) {
            BsonValue part;
            if (!bson_find(it->value.v.doc.data, it->value.v.doc.len, names[i], &part)) {
                return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 17080, "Missing '%s' parameter to $cond", names[i]);
            }
            rc = add_kid(e, &part, NULL, depth, err);
        }
    } else if (it->value.type == BSON_TYPE_ARRAY) {
        BsonIter args;
        bson_iter_init_value(&args, &it->value);
        while (rc == NOSQLITE_OK && bson_iter_next(&args)) {
            rc = add_kid(e, &args.value, NULL, depth, err);
        }
    } else {
        rc = add_kid(e, &it->value, NULL, depth, err);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if ((int)e->nkids < op->min_args || (op->max_args >= 0 && (int)e->nkids > op->max_args)) {
        if (op->min_args == op->max_args) {
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16020, "Expression %s takes exactly %d arguments. %zu were passed in.",
                            op->name, op->min_args, e->nkids);
        }
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16020, "Expression %s takes at least %d arguments.", op->name,
                        op->min_args);
    }
    return NOSQLITE_OK;
}

static int compile_rec(const BsonValue *spec, Expr **out, int depth, NsError *err) {
    *out = NULL;
    if (depth > BSON_MAX_DEPTH) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE, "expression is nested too deeply");
    }
    Expr *e = calloc(1, sizeof(Expr));
    if (e == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    int rc = NOSQLITE_OK;
    if (spec->type == BSON_TYPE_STRING && spec->v.str.len > 0 && spec->v.str.data[0] == '$') {
        const char *s = spec->v.str.data;
        size_t n = spec->v.str.len;
        if (n >= 2 && s[1] == '$') {
            const char *dot = memchr(s + 2, '.', n - 2);
            size_t name_len = dot != NULL ? (size_t)(dot - (s + 2)) : n - 2;
            e->kind = X_VAR;
            if (name_len == 4 && memcmp(s + 2, "ROOT", 4) == 0) {
                e->var = VAR_ROOT;
            } else if (name_len == 7 && memcmp(s + 2, "CURRENT", 7) == 0) {
                e->var = VAR_ROOT;
            } else if (name_len == 6 && memcmp(s + 2, "REMOVE", 6) == 0) {
                e->var = VAR_REMOVE;
            } else if (name_len == 3 && memcmp(s + 2, "NOW", 3) == 0) {
                e->var = VAR_NOW;
            } else {
                rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 17276, "Use of undefined variable: %.*s", (int)name_len,
                              s + 2);
            }
            if (rc == NOSQLITE_OK && dot != NULL) {
                rc = copy_path(e, dot + 1, n - (size_t)(dot + 1 - s), err);
            }
        } else {
            e->kind = X_FIELD;
            rc = copy_path(e, s + 1, n - 1, err);
        }
    } else if (spec->type == BSON_TYPE_DOCUMENT) {
        BsonIter it;
        bson_iter_init_value(&it, spec);
        const char *first = bson_first_key(spec->v.doc.data, spec->v.doc.len);
        if (first != NULL && first[0] == '$') {
            if (bson_count_keys(spec->v.doc.data, spec->v.doc.len) != 1) {
                rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 15983,
                              "An object representing an expression must have exactly one field");
            } else {
                bson_iter_next(&it);
                rc = compile_operator(e, &it, depth, err);
            }
        } else {
            e->kind = X_OBJECT;
            while (rc == NOSQLITE_OK && bson_iter_next(&it)) {
                if (it.key[0] == '$' || memchr(it.key, '.', it.key_len) != NULL || it.key_len == 0) {
                    rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16412, "Invalid field name in expression object: '%s'",
                                  it.key);
                } else {
                    rc = add_kid(e, &it.value, it.key, depth, err);
                }
            }
        }
    } else if (spec->type == BSON_TYPE_ARRAY) {
        e->kind = X_ARRAY;
        BsonIter it;
        bson_iter_init_value(&it, spec);
        while (rc == NOSQLITE_OK && bson_iter_next(&it)) {
            rc = add_kid(e, &it.value, NULL, depth, err);
        }
    } else {
        rc = literal(spec, e, err);
    }
    if (rc != NOSQLITE_OK) {
        expr_free(e);
        return rc;
    }
    *out = e;
    return NOSQLITE_OK;
}

int expr_compile(const BsonValue *spec, Expr **out, NsError *err) {
    return compile_rec(spec, out, 1, err);
}

bool expr_is_operator_object(const BsonValue *spec) {
    if (spec->type != BSON_TYPE_DOCUMENT) {
        return false;
    }
    const char *first = bson_first_key(spec->v.doc.data, spec->v.doc.len);
    return first != NULL && first[0] == '$';
}

/* ---- evaluation ----------------------------------------------------------------- */

int expr_eval(const Expr *e, const ExprVars *vars, XValue *out, NsError *err) {
    memset(out, 0, sizeof(*out));
    BsonValue root = bson_document_value(vars->root, vars->root_len, false);
    switch (e->kind) {
        case X_LITERAL:
            set_value(out, e->lit);
            return NOSQLITE_OK;
        case X_FIELD:
            return eval_path(&root, e->path, e->path_len, out, err);
        case X_VAR:
            if (e->var == VAR_REMOVE) {
                set_missing(out);
                return NOSQLITE_OK;
            }
            if (e->var == VAR_NOW) {
                BsonValue d;
                d.type = BSON_TYPE_DATETIME;
                d.v.datetime = vars->now_ms != 0 ? vars->now_ms : plat_time_now_ms();
                set_value(out, d);
                return NOSQLITE_OK;
            }
            return eval_path(&root, e->path != NULL ? e->path : "", e->path_len, out, err);
        case X_OBJECT:
        case X_ARRAY: {
            bool is_array = e->kind == X_ARRAY;
            BsonBuilder b;
            bson_builder_init(&b);
            b.is_array[0] = is_array;
            for (size_t i = 0; i < e->nkids; i++) {
                XValue x;
                int rc = expr_eval(e->kids[i], vars, &x, err);
                if (rc != NOSQLITE_OK) {
                    bson_builder_free(&b);
                    return rc;
                }
                if (!x.missing) {
                    bson_append_value(&b, is_array ? NULL : e->keys[i], &x.v);
                } else if (is_array) {
                    bson_append_null(&b, NULL);
                }
                xvalue_free(&x);
            }
            BsonDoc d = {0};
            int rc = bson_builder_finish(&b, &d);
            bson_builder_free(&b);
            if (rc != NOSQLITE_OK) {
                return ns_error_from_rc(err, rc);
            }
            set_doc(out, &d, is_array);
            return NOSQLITE_OK;
        }
        case X_OP:
            return e->op->eval(e, vars, out, err);
    }
    return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
}
