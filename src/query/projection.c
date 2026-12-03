#include "projection.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../errors/storage_error.h"
#include "../platform/platform.h"
#include "expr.h"

typedef enum { P_SUB, P_INCLUDE, P_EXCLUDE, P_EXPR } PKind;

typedef struct PNode {
    char *name;
    size_t name_len;
    PKind kind;
    Expr *expr;
    struct PNode **kids;
    size_t nkids;
} PNode;

struct Projection {
    ProjMode mode;
    bool inclusion;
    bool exclude_id;
    PNode root;
};

static const uint8_t EMPTY_DOC[5] = {5, 0, 0, 0, 0};

static void pnode_clear(PNode *n) {
    for (size_t i = 0; i < n->nkids; i++) {
        pnode_clear(n->kids[i]);
        free(n->kids[i]);
    }
    free(n->kids);
    free(n->name);
    expr_free(n->expr);
    memset(n, 0, sizeof(*n));
}

void projection_free(Projection *p) {
    if (p != NULL) {
        pnode_clear(&p->root);
        free(p);
    }
}

static PNode *find_kid(const PNode *n, const char *name, size_t len) {
    for (size_t i = 0; i < n->nkids; i++) {
        if (n->kids[i]->name_len == len && memcmp(n->kids[i]->name, name, len) == 0) {
            return n->kids[i];
        }
    }
    return NULL;
}

static PNode *add_kid(PNode *n, const char *name, size_t len) {
    PNode **kids = realloc(n->kids, (n->nkids + 1) * sizeof(PNode *));
    if (kids == NULL) {
        return NULL;
    }
    n->kids = kids;
    PNode *k = calloc(1, sizeof(PNode));
    if (k == NULL) {
        return NULL;
    }
    k->name = malloc(len + 1);
    if (k->name == NULL) {
        free(k);
        return NULL;
    }
    memcpy(k->name, name, len);
    k->name[len] = '\0';
    k->name_len = len;
    k->kind = P_SUB;
    n->kids[n->nkids++] = k;
    return k;
}

static int collision(NsError *err, const char *path, size_t len) {
    return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 31249, "Path collision at %.*s", (int)len, path);
}

/* Inserts a dotted path ending in a terminal node of `kind`. */
static int insert_path(PNode *root, const char *path, size_t len, PKind kind, const BsonValue *expr_spec,
                       NsError *err) {
    PNode *cur = root;
    size_t pos = 0;
    for (;;) {
        const char *dot = memchr(path + pos, '.', len - pos);
        size_t comp = dot != NULL ? (size_t)(dot - (path + pos)) : len - pos;
        if (comp == 0 || path[pos] == '$') {
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16410, "Invalid projection path: '%.*s'", (int)len, path);
        }
        PNode *next = find_kid(cur, path + pos, comp);
        if (dot == NULL) {
            if (next != NULL) {
                return collision(err, path, len);
            }
            next = add_kid(cur, path + pos, comp);
            if (next == NULL) {
                return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
            }
            next->kind = kind;
            if (kind == P_EXPR) {
                return expr_compile(expr_spec, &next->expr, err);
            }
            return NOSQLITE_OK;
        }
        if (next == NULL) {
            next = add_kid(cur, path + pos, comp);
            if (next == NULL) {
                return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
            }
        } else if (next->kind != P_SUB) {
            return collision(err, path, len);
        }
        cur = next;
        pos += comp + 1;
    }
}

typedef struct Build {
    Projection *p;
    bool has_include, has_exclude, has_expr;
    char first_include[128], first_exclude[128];
} Build;

static int add_spec(Build *b, PNode *root, const char *prefix, const BsonValue *spec, int depth, NsError *err) {
    if (depth > 64) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE, "projection is nested too deeply");
    }
    BsonIter it;
    bson_iter_init_value(&it, spec);
    while (bson_iter_next(&it)) {
        /* Full dotted path of this entry. */
        size_t plen = strlen(prefix);
        size_t full_len = plen + (plen ? 1 : 0) + it.key_len;
        char *full = malloc(full_len + 1);
        if (full == NULL) {
            return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        }
        memcpy(full, prefix, plen);
        if (plen) {
            full[plen] = '.';
        }
        memcpy(full + plen + (plen ? 1 : 0), it.key, it.key_len + 1);

        int rc = NOSQLITE_OK;
        const BsonValue *v = &it.value;
        bool is_id = strcmp(full, "_id") == 0;
        if (it.key_len == 0 || it.key[0] == '$') {
            rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 16410,
                          "FieldPath field names may not start with '$' or be empty: '%s'", full);
        } else if (b->p->mode == PROJ_ADD_FIELDS) {
            if (v->type == BSON_TYPE_DOCUMENT && !expr_is_operator_object(v) &&
                !bson_is_empty(v->v.doc.data, v->v.doc.len)) {
                rc = add_spec(b, root, full, v, depth + 1, err);
            } else {
                rc = insert_path(root, full, full_len, P_EXPR, v, err);
            }
        } else if (bson_is_number(v) || v->type == BSON_TYPE_BOOL) {
            bool include = bson_is_truthy(v);
            if (is_id) {
                b->p->exclude_id = !include;
                if (include) {
                    rc = insert_path(root, full, full_len, P_INCLUDE, NULL, err);
                }
            } else {
                rc = insert_path(root, full, full_len, include ? P_INCLUDE : P_EXCLUDE, NULL, err);
                if (include && !b->has_include) {
                    snprintf(b->first_include, sizeof(b->first_include), "%s", full);
                }
                if (!include && !b->has_exclude) {
                    snprintf(b->first_exclude, sizeof(b->first_exclude), "%s", full);
                }
                b->has_include = b->has_include || include;
                b->has_exclude = b->has_exclude || !include;
            }
        } else if (v->type == BSON_TYPE_DOCUMENT && !expr_is_operator_object(v)) {
            if (bson_is_empty(v->v.doc.data, v->v.doc.len)) {
                rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, 51270,
                              "An empty sub-projection is not a valid value. Found empty object at path %s", full);
            } else {
                rc = add_spec(b, root, full, v, depth + 1, err);
            }
        } else {
            if (v->type == BSON_TYPE_DOCUMENT && b->p->mode == PROJ_FIND) {
                const char *op = bson_first_key(v->v.doc.data, v->v.doc.len);
                if (strcmp(op, "$slice") == 0 || strcmp(op, "$elemMatch") == 0 || strcmp(op, "$meta") == 0) {
                    free(full);
                    return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_NOT_IMPLEMENTED,
                                    "the %s projection operator is not supported by noSqlite", op);
                }
            }
            rc = insert_path(root, full, full_len, P_EXPR, v, err);
            if (!is_id) {
                if (!b->has_expr && !b->has_include) {
                    snprintf(b->first_include, sizeof(b->first_include), "%s", full);
                }
                b->has_expr = true;
            }
        }
        free(full);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    return NOSQLITE_OK;
}

int projection_compile(const uint8_t *spec, size_t len, ProjMode mode, Projection **out, NsError *err) {
    *out = NULL;
    if (spec == NULL || len == 0) {
        spec = EMPTY_DOC;
        len = sizeof(EMPTY_DOC);
    }
    if (bson_validate(spec, len, BSON_MAX_BUILD_SIZE) != NOSQLITE_OK) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE, "invalid projection document");
    }
    if (bson_is_empty(spec, len)) {
        if (mode == PROJ_FIND) {
            return NOSQLITE_OK;
        }
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 51272,
                        mode == PROJ_PROJECT ? "$project specification must have at least one field"
                                             : "$addFields specification must have at least one field");
    }
    Projection *p = calloc(1, sizeof(Projection));
    if (p == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    p->mode = mode;
    Build b = {.p = p};
    BsonValue root = bson_document_value(spec, len, false);
    int rc = add_spec(&b, &p->root, "", &root, 1, err);
    if (rc == NOSQLITE_OK && mode != PROJ_ADD_FIELDS) {
        if (b.has_exclude && (b.has_include || b.has_expr)) {
            rc = b.has_include ? ns_error(err, NOSQLITE_ERR_BAD_QUERY, 31254,
                                          "Cannot do exclusion on field %s in inclusion projection", b.first_exclude)
                               : ns_error(err, NOSQLITE_ERR_BAD_QUERY, 31252,
                                          "Cannot use expression on field %s in exclusion projection",
                                          b.first_include);
        }
        /* Only {_id: 0} or {_id: 1} given: decide from _id itself. */
        p->inclusion = b.has_include || b.has_expr || (!b.has_exclude && !p->exclude_id);
    }
    if (rc != NOSQLITE_OK) {
        projection_free(p);
        return rc;
    }
    *out = p;
    return NOSQLITE_OK;
}

/* ---- applying ------------------------------------------------------------------- */

typedef struct Apply {
    const Projection *p;
    ExprVars vars;
    NsError *err;
    int rc;
} Apply;

static bool append_expr(Apply *a, const PNode *n, BsonBuilder *b, const char *key, size_t key_len) {
    XValue x;
    a->rc = expr_eval(n->expr, &a->vars, &x, a->err);
    if (a->rc != NOSQLITE_OK) {
        return false;
    }
    if (!x.missing) {
        bson_append_value_n(b, key, key_len, &x.v);
    }
    xvalue_free(&x);
    return true;
}

static bool has_expressions(const PNode *n) {
    if (n->kind == P_EXPR) {
        return true;
    }
    for (size_t i = 0; i < n->nkids; i++) {
        if (has_expressions(n->kids[i])) {
            return true;
        }
    }
    return false;
}

static void apply_inclusion(Apply *a, const PNode *node, const BsonValue *doc, BsonBuilder *b, bool top);

static void include_array(Apply *a, const PNode *node, const BsonValue *arr, BsonBuilder *b) {
    BsonIter it;
    bson_iter_init_value(&it, arr);
    while (a->rc == NOSQLITE_OK && bson_iter_next(&it)) {
        if (it.value.type == BSON_TYPE_DOCUMENT) {
            bson_begin_document(b, NULL);
            apply_inclusion(a, node, &it.value, b, false);
            bson_end(b);
        } else if (it.value.type == BSON_TYPE_ARRAY) {
            bson_begin_array(b, NULL);
            include_array(a, node, &it.value, b);
            bson_end(b);
        }
    }
}

static void apply_inclusion(Apply *a, const PNode *node, const BsonValue *doc, BsonBuilder *b, bool top) {
    if (top && !a->p->exclude_id) {
        const PNode *idn = find_kid(node, "_id", 3);
        if (idn != NULL && idn->kind == P_EXPR) {
            if (!append_expr(a, idn, b, "_id", 3)) {
                return;
            }
        } else {
            BsonValue id;
            if (bson_find(doc->v.doc.data, doc->v.doc.len, "_id", &id)) {
                bson_append_value(b, "_id", &id);
            }
        }
    }
    bool small[32] = {false};
    bool *seen = node->nkids <= 32 ? small : calloc(node->nkids, sizeof(bool));
    if (seen == NULL) {
        a->rc = ns_error_from_rc(a->err, NOSQLITE_ERR_OUT_OF_MEMORY);
        return;
    }
    BsonIter it;
    bson_iter_init_value(&it, doc);
    while (a->rc == NOSQLITE_OK && bson_iter_next(&it)) {
        if (top && it.key_len == 3 && memcmp(it.key, "_id", 3) == 0) {
            continue;
        }
        const PNode *kid = NULL;
        for (size_t i = 0; i < node->nkids; i++) {
            if (node->kids[i]->name_len == it.key_len && memcmp(node->kids[i]->name, it.key, it.key_len) == 0) {
                kid = node->kids[i];
                seen[i] = true;
                break;
            }
        }
        if (kid == NULL || kid->kind == P_EXPR) {
            continue; /* computed fields come after the included ones */
        }
        if (kid->kind == P_INCLUDE) {
            bson_append_iter(b, &it);
        } else if (kid->kind == P_SUB) {
            if (it.value.type == BSON_TYPE_DOCUMENT) {
                bson_begin_document_n(b, it.key, it.key_len);
                apply_inclusion(a, kid, &it.value, b, false);
                bson_end(b);
            } else if (it.value.type == BSON_TYPE_ARRAY) {
                bson_begin_array_n(b, it.key, it.key_len);
                include_array(a, kid, &it.value, b);
                bson_end(b);
            }
        }
    }
    BsonValue empty = bson_document_value(EMPTY_DOC, sizeof(EMPTY_DOC), false);
    for (size_t i = 0; a->rc == NOSQLITE_OK && i < node->nkids; i++) {
        const PNode *kid = node->kids[i];
        if (top && kid->name_len == 3 && memcmp(kid->name, "_id", 3) == 0) {
            continue;
        }
        if (kid->kind == P_EXPR) {
            append_expr(a, kid, b, kid->name, kid->name_len);
        } else if (kid->kind == P_SUB && !seen[i] && has_expressions(kid)) {
            bson_begin_document_n(b, kid->name, kid->name_len);
            apply_inclusion(a, kid, &empty, b, false);
            bson_end(b);
        }
    }
    if (seen != small) {
        free(seen);
    }
}

static void apply_exclusion(Apply *a, const PNode *node, const BsonValue *doc, BsonBuilder *b, bool top);

static void exclude_array(Apply *a, const PNode *node, const BsonValue *arr, BsonBuilder *b) {
    BsonIter it;
    bson_iter_init_value(&it, arr);
    while (bson_iter_next(&it)) {
        if (it.value.type == BSON_TYPE_DOCUMENT) {
            bson_begin_document(b, NULL);
            apply_exclusion(a, node, &it.value, b, false);
            bson_end(b);
        } else if (it.value.type == BSON_TYPE_ARRAY) {
            bson_begin_array(b, NULL);
            exclude_array(a, node, &it.value, b);
            bson_end(b);
        } else {
            bson_append_value(b, NULL, &it.value);
        }
    }
}

static void apply_exclusion(Apply *a, const PNode *node, const BsonValue *doc, BsonBuilder *b, bool top) {
    BsonIter it;
    bson_iter_init_value(&it, doc);
    while (bson_iter_next(&it)) {
        if (top && a->p->exclude_id && it.key_len == 3 && memcmp(it.key, "_id", 3) == 0) {
            continue;
        }
        const PNode *kid = find_kid(node, it.key, it.key_len);
        if (kid == NULL || kid->kind == P_INCLUDE) {
            bson_append_iter(b, &it);
        } else if (kid->kind == P_SUB) {
            if (it.value.type == BSON_TYPE_DOCUMENT) {
                bson_begin_document_n(b, it.key, it.key_len);
                apply_exclusion(a, kid, &it.value, b, false);
                bson_end(b);
            } else if (it.value.type == BSON_TYPE_ARRAY) {
                bson_begin_array_n(b, it.key, it.key_len);
                exclude_array(a, kid, &it.value, b);
                bson_end(b);
            } else {
                bson_append_iter(b, &it);
            }
        }
        /* P_EXCLUDE: dropped */
    }
}

static void apply_add_fields(Apply *a, const PNode *node, const BsonValue *doc, BsonBuilder *b) {
    bool small[32] = {false};
    bool *seen = node->nkids <= 32 ? small : calloc(node->nkids, sizeof(bool));
    if (seen == NULL) {
        a->rc = ns_error_from_rc(a->err, NOSQLITE_ERR_OUT_OF_MEMORY);
        return;
    }
    BsonValue empty = bson_document_value(EMPTY_DOC, sizeof(EMPTY_DOC), false);
    BsonIter it;
    bson_iter_init_value(&it, doc);
    while (a->rc == NOSQLITE_OK && bson_iter_next(&it)) {
        const PNode *kid = NULL;
        for (size_t i = 0; i < node->nkids; i++) {
            if (node->kids[i]->name_len == it.key_len && memcmp(node->kids[i]->name, it.key, it.key_len) == 0) {
                kid = node->kids[i];
                seen[i] = true;
                break;
            }
        }
        if (kid == NULL) {
            bson_append_iter(b, &it);
        } else if (kid->kind == P_EXPR) {
            append_expr(a, kid, b, it.key, it.key_len); /* replaced in place ($$REMOVE drops it) */
        } else if (it.value.type == BSON_TYPE_DOCUMENT) {
            bson_begin_document_n(b, it.key, it.key_len);
            apply_add_fields(a, kid, &it.value, b);
            bson_end(b);
        } else if (it.value.type == BSON_TYPE_ARRAY) {
            bson_begin_array_n(b, it.key, it.key_len);
            BsonIter el;
            bson_iter_init_value(&el, &it.value);
            while (a->rc == NOSQLITE_OK && bson_iter_next(&el)) {
                bson_begin_document(b, NULL);
                apply_add_fields(a, kid, el.value.type == BSON_TYPE_DOCUMENT ? &el.value : &empty, b);
                bson_end(b);
            }
            bson_end(b);
        } else {
            bson_begin_document_n(b, it.key, it.key_len);
            apply_add_fields(a, kid, &empty, b);
            bson_end(b);
        }
    }
    for (size_t i = 0; a->rc == NOSQLITE_OK && i < node->nkids; i++) {
        if (seen[i]) {
            continue;
        }
        const PNode *kid = node->kids[i];
        if (kid->kind == P_EXPR) {
            append_expr(a, kid, b, kid->name, kid->name_len);
        } else {
            bson_begin_document_n(b, kid->name, kid->name_len);
            apply_add_fields(a, kid, &empty, b);
            bson_end(b);
        }
    }
    if (seen != small) {
        free(seen);
    }
}

int projection_apply(const Projection *p, const uint8_t *doc, size_t len, BsonDoc *out, NsError *err) {
    if (p == NULL) {
        return bson_doc_copy(out, doc, len);
    }
    Apply a = {.p = p, .err = err, .rc = NOSQLITE_OK};
    a.vars.root = doc;
    a.vars.root_len = len;
    a.vars.now_ms = 0;
    BsonValue root = bson_document_value(doc, len, false);
    BsonBuilder b;
    bson_builder_init(&b);
    if (p->mode == PROJ_ADD_FIELDS) {
        apply_add_fields(&a, &p->root, &root, &b);
    } else if (p->inclusion) {
        apply_inclusion(&a, &p->root, &root, &b, true);
    } else {
        apply_exclusion(&a, &p->root, &root, &b, true);
    }
    int rc = a.rc;
    if (rc == NOSQLITE_OK) {
        rc = bson_builder_finish(&b, out);
        if (rc != NOSQLITE_OK) {
            ns_error_from_rc(err, rc);
        }
    }
    bson_builder_free(&b);
    return rc;
}
