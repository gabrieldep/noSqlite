#include "query.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/index/primary_index.h"
#include "../core/util/buf.h"
#include "../errors/storage_error.h"
#include "matcher.h"
#include "path.h"
#include "projection.h"
#include "sort.h"
#include "update.h"

#define SORT_MEMORY_LIMIT (100u * 1024u * 1024u)

struct FindCursor {
    Buf keys;      /* canonical _id keys, back to back */
    size_t *offs;  /* n + 1 offsets into keys */
    size_t n, cap; /* number of keys */
    size_t pos;
    Projection *proj;
    FindStats stats;
};

/* ---- cursor ------------------------------------------------------------------ */

static int cursor_add_key(FindCursor *cur, const uint8_t *doc, size_t len) {
    BsonValue id;
    if (!bson_find(doc, len, "_id", &id)) {
        return NOSQLITE_ERR_FILE_CORRUPTED;
    }
    if (cur->n + 2 > cur->cap) {
        size_t cap = cur->cap ? cur->cap * 2 : 64;
        size_t *grown = realloc(cur->offs, cap * sizeof(size_t));
        if (grown == NULL) {
            return NOSQLITE_ERR_OUT_OF_MEMORY;
        }
        cur->offs = grown;
        cur->cap = cap;
    }
    if (cur->n == 0) {
        cur->offs[0] = 0;
    }
    if (!bson_key_append(&cur->keys, &id)) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    cur->n++;
    cur->offs[cur->n] = cur->keys.len;
    return NOSQLITE_OK;
}

int find_cursor_next(FindCursor *cur, Collection *c, BsonDoc *out, NsError *err) {
    while (cur != NULL && cur->pos < cur->n) {
        size_t i = cur->pos++;
        RecordLocation loc;
        int rc = collection_locate_key(c, cur->keys.data + cur->offs[i], cur->offs[i + 1] - cur->offs[i], &loc);
        if (rc == NOSQLITE_ERR_NOT_FOUND) {
            continue; /* deleted after the query ran */
        }
        BsonDoc doc = {0};
        if (rc == NOSQLITE_OK) {
            rc = collection_read(c, loc, &doc);
        }
        if (rc != NOSQLITE_OK) {
            ns_error_from_rc(err, rc);
            return -rc;
        }
        if (cur->proj == NULL) {
            *out = doc;
            return 1;
        }
        rc = projection_apply(cur->proj, doc.data, doc.len, out, err);
        bson_doc_free(&doc);
        if (rc != NOSQLITE_OK) {
            return -rc;
        }
        return 1;
    }
    return 0;
}

size_t find_cursor_remaining(const FindCursor *cur) {
    return cur == NULL ? 0 : cur->n - cur->pos;
}

const FindStats *find_cursor_stats(const FindCursor *cur) {
    return cur == NULL ? NULL : &cur->stats;
}

void find_cursor_close(FindCursor *cur) {
    if (cur != NULL) {
        buf_free(&cur->keys);
        free(cur->offs);
        projection_free(cur->proj);
        free(cur);
    }
}

/* ---- planner -------------------------------------------------------------------- */

/*
 * Candidate documents come from one access path; the full filter is always
 * applied to each candidate, so an index only changes how many documents
 * are examined, never the result:
 *   - _id equality or $in            -> primary index lookups
 *   - first field of a secondary index with equality, $in or a range
 *   - a secondary index whose key pattern starts with the sort keys
 *     (not multikey, not sparse)     -> results already in sort order
 *   - otherwise                      -> collection scan
 */

typedef int (*MatchVisitor)(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx);

typedef struct FieldPred {
    const char *path;
    size_t len;
    bool has_eq;
    BsonValue eq;
    bool has_in;
    BsonValue in; /* the array */
    bool has_lo, lo_incl, has_hi, hi_incl;
    BsonValue lo, hi;
} FieldPred;

#define MAX_PREDS 32

typedef struct Preds {
    FieldPred p[MAX_PREDS];
    size_t n;
} Preds;

static bool indexable(const BsonValue *v) {
    return v->type != BSON_TYPE_NULL && v->type != BSON_TYPE_UNDEFINED && v->type != BSON_TYPE_ARRAY &&
           v->type != BSON_TYPE_REGEX && v->type != BSON_TYPE_MINKEY && v->type != BSON_TYPE_MAXKEY;
}

static FieldPred *pred_for(Preds *ps, const char *path, size_t len) {
    for (size_t i = 0; i < ps->n; i++) {
        if (ps->p[i].len == len && memcmp(ps->p[i].path, path, len) == 0) {
            return &ps->p[i];
        }
    }
    if (ps->n == MAX_PREDS) {
        return NULL;
    }
    FieldPred *p = &ps->p[ps->n++];
    memset(p, 0, sizeof(*p));
    p->path = path;
    p->len = len;
    return p;
}

static bool all_indexable(const BsonValue *arr) {
    BsonIter it;
    if (!bson_iter_init_value(&it, arr)) {
        return false;
    }
    while (bson_iter_next(&it)) {
        if (!indexable(&it.value) || it.value.type == BSON_TYPE_DOCUMENT) {
            return false;
        }
    }
    return true;
}

static void collect_preds(const BsonValue *filter, Preds *ps, int depth) {
    if (depth > 8) {
        return;
    }
    BsonIter it;
    if (!bson_iter_init_value(&it, filter)) {
        return;
    }
    while (bson_iter_next(&it)) {
        if (it.key[0] == '$') {
            if (strcmp(it.key, "$and") == 0 && it.value.type == BSON_TYPE_ARRAY) {
                BsonIter el;
                bson_iter_init_value(&el, &it.value);
                while (bson_iter_next(&el)) {
                    if (el.value.type == BSON_TYPE_DOCUMENT) {
                        collect_preds(&el.value, ps, depth + 1);
                    }
                }
            }
            continue;
        }
        bool ops = it.value.type == BSON_TYPE_DOCUMENT && bson_first_key(it.value.v.doc.data, it.value.v.doc.len) != NULL &&
                   bson_first_key(it.value.v.doc.data, it.value.v.doc.len)[0] == '$';
        if (!ops) {
            if (indexable(&it.value)) {
                FieldPred *p = pred_for(ps, it.key, it.key_len);
                if (p != NULL) {
                    p->has_eq = true;
                    p->eq = it.value;
                }
            }
            continue;
        }
        FieldPred *p = pred_for(ps, it.key, it.key_len);
        if (p == NULL) {
            continue;
        }
        BsonIter op;
        bson_iter_init_value(&op, &it.value);
        while (bson_iter_next(&op)) {
            const BsonValue *v = &op.value;
            if (strcmp(op.key, "$eq") == 0 && indexable(v)) {
                p->has_eq = true;
                p->eq = *v;
            } else if (strcmp(op.key, "$in") == 0 && v->type == BSON_TYPE_ARRAY && all_indexable(v)) {
                p->has_in = true;
                p->in = *v;
            } else if ((strcmp(op.key, "$gt") == 0 || strcmp(op.key, "$gte") == 0) && indexable(v)) {
                p->has_lo = true;
                p->lo = *v;
                p->lo_incl = op.key[3] == 'e';
            } else if ((strcmp(op.key, "$lt") == 0 || strcmp(op.key, "$lte") == 0) && indexable(v)) {
                p->has_hi = true;
                p->hi = *v;
                p->hi_incl = op.key[3] == 'e';
            }
        }
        /* A range mixing types can never match: keep the lower bound only. */
        if (p->has_lo && p->has_hi && bson_type_rank(p->lo.type) != bson_type_rank(p->hi.type)) {
            p->has_hi = false;
        }
    }
}

typedef enum { PLAN_SCAN, PLAN_ID, PLAN_INDEX } PlanKind;

typedef struct Plan {
    PlanKind kind;
    SecondaryIndex *index;
    const FieldPred *pred; /* bounds on the index's first field, NULL = whole index */
    bool reverse;
    bool sorted; /* candidates arrive in the requested sort order */
} Plan;

static int sort_alignment(const SecondaryIndex *si, const SortSpec *sort) {
    if (sort == NULL || sort->n == 0 || sort->n > sindex_field_count(si)) {
        return 0;
    }
    int sign = 0;
    for (size_t i = 0; i < sort->n; i++) {
        const char *f = sindex_field(si, i);
        if (strlen(f) != sort->keys[i].len || memcmp(f, sort->keys[i].path, sort->keys[i].len) != 0) {
            return 0;
        }
        int s = sindex_direction(si, i) * sort->keys[i].dir;
        if (sign != 0 && s != sign) {
            return 0;
        }
        sign = s;
    }
    return sign; /* 1: forward, -1: backward */
}

static double score(const SecondaryIndex *si, const FieldPred *p) {
    double s = p->has_eq ? 3.0 : p->has_in ? 2.0 : (p->has_lo && p->has_hi) ? 1.5 : (p->has_lo || p->has_hi) ? 1.0 : 0.0;
    if (s > 0 && sindex_spec(si)->unique) {
        s += 0.5;
    }
    return s;
}

static const FieldPred *find_pred(const Preds *ps, const char *field) {
    size_t n = strlen(field);
    for (size_t i = 0; i < ps->n; i++) {
        if (ps->p[i].len == n && memcmp(ps->p[i].path, field, n) == 0) {
            return &ps->p[i];
        }
    }
    return NULL;
}

static int make_plan(Collection *c, const Preds *ps, const SortSpec *sort, const uint8_t *hint, size_t hint_len,
                     Plan *plan, NsError *err) {
    memset(plan, 0, sizeof(*plan));
    plan->kind = PLAN_SCAN;
    SecondaryIndex *forced = NULL;
    if (hint != NULL && hint_len > 0) {
        BsonValue h;
        if (bson_find(hint, hint_len, "$hint", &h) && h.type == BSON_TYPE_STRING) {
            if (strcmp(h.v.str.data, "_id_") != 0) {
                forced = collection_find_index(c, h.v.str.data);
                if (forced == NULL) {
                    return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE,
                                    "hint provided does not correspond to an existing index");
                }
            }
        } else if (bson_find(hint, hint_len, "$hint", &h) && h.type == BSON_TYPE_DOCUMENT) {
            BsonValue nat;
            if (bson_find(h.v.doc.data, h.v.doc.len, "$natural", &nat)) {
                return NOSQLITE_OK;
            }
            BsonValue id;
            bool id_only = bson_count_keys(h.v.doc.data, h.v.doc.len) == 1 && bson_find(h.v.doc.data, h.v.doc.len, "_id", &id);
            for (size_t i = 0; !id_only && i < collection_index_count(c); i++) {
                const IndexSpec *s = sindex_spec(collection_index_at(c, i));
                if (s->key.len == h.v.doc.len && memcmp(s->key.data, h.v.doc.data, s->key.len) == 0) {
                    forced = collection_index_at(c, i);
                }
            }
            if (forced == NULL && !id_only) {
                return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE,
                                "hint provided does not correspond to an existing index");
            }
        }
    }
    if (forced != NULL) {
        plan->kind = PLAN_INDEX;
        plan->index = forced;
        plan->pred = find_pred(ps, sindex_field(forced, 0));
        if (plan->pred != NULL && score(forced, plan->pred) == 0) {
            plan->pred = NULL;
        }
        int align = sindex_is_multikey(forced) || (plan->pred != NULL && plan->pred->has_in) ? 0 : sort_alignment(forced, sort);
        plan->sorted = align != 0;
        plan->reverse = align < 0;
        return NOSQLITE_OK;
    }
    const FieldPred *idp = find_pred(ps, "_id");
    if (idp != NULL && (idp->has_eq || idp->has_in)) {
        plan->kind = PLAN_ID;
        plan->pred = idp;
        return NOSQLITE_OK;
    }
    double best = 0.0;
    for (size_t i = 0; i < collection_index_count(c); i++) {
        SecondaryIndex *si = collection_index_at(c, i);
        const FieldPred *p = find_pred(ps, sindex_field(si, 0));
        double s = p != NULL ? score(si, p) : 0.0;
        if (s > best) {
            best = s;
            plan->kind = PLAN_INDEX;
            plan->index = si;
            plan->pred = p;
        }
    }
    if (plan->kind == PLAN_INDEX) {
        int align = sindex_is_multikey(plan->index) || plan->pred->has_in ? 0 : sort_alignment(plan->index, sort);
        plan->sorted = align != 0;
        plan->reverse = align < 0;
        return NOSQLITE_OK;
    }
    /* No usable predicate: an index can still provide the sort order. */
    for (size_t i = 0; sort != NULL && sort->n > 0 && i < collection_index_count(c); i++) {
        SecondaryIndex *si = collection_index_at(c, i);
        if (sindex_is_multikey(si) || sindex_spec(si)->sparse) {
            continue;
        }
        int align = sort_alignment(si, sort);
        if (align != 0) {
            plan->kind = PLAN_INDEX;
            plan->index = si;
            plan->pred = NULL;
            plan->sorted = true;
            plan->reverse = align < 0;
            return NOSQLITE_OK;
        }
    }
    return NOSQLITE_OK;
}

/* ---- plan execution ------------------------------------------------------------------ */

typedef struct Exec {
    Collection *c;
    Matcher *m;
    MatchVisitor visit;
    void *ctx;
    FindStats *stats;
    PrimaryIndex *seen; /* dedupe for multikey indexes and $in */
    int rc;
    bool stop;
} Exec;

static int consider(Exec *e, RecordLocation loc, const uint8_t *doc, size_t len) {
    e->stats->docs_examined++;
    if (!matcher_matches(e->m, doc, len)) {
        return 0;
    }
    int r = e->visit(loc, doc, len, e->ctx);
    e->stop = r != 0;
    return r;
}

static int scan_visitor(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    return consider(ctx, loc, doc, len);
}

static int fetch_and_consider(Exec *e, RecordLocation loc) {
    if (e->seen != NULL) {
        uint8_t key[6] = {(uint8_t)loc.page_id, (uint8_t)(loc.page_id >> 8), (uint8_t)(loc.page_id >> 16),
                          (uint8_t)(loc.page_id >> 24), (uint8_t)loc.slot, (uint8_t)(loc.slot >> 8)};
        if (primary_index_get(e->seen, key, sizeof(key), NULL) == NOSQLITE_OK) {
            return 0;
        }
        e->rc = primary_index_put(e->seen, key, sizeof(key), loc);
        if (e->rc != NOSQLITE_OK) {
            return 1;
        }
    }
    BsonDoc doc = {0};
    e->rc = collection_read(e->c, loc, &doc);
    if (e->rc != NOSQLITE_OK) {
        return 1;
    }
    int r = consider(e, loc, doc.data, doc.len);
    bson_doc_free(&doc);
    return r;
}

static int index_visitor(RecordLocation loc, void *ctx) {
    return fetch_and_consider(ctx, loc);
}

static int run_plan(const Plan *plan, Exec *e) {
    if (plan->kind == PLAN_SCAN) {
        return collection_scan_records(e->c, scan_visitor, e);
    }
    if (plan->kind == PLAN_ID) {
        snprintf(e->stats->index_used, sizeof(e->stats->index_used), "_id_");
        BsonIter it;
        bool many = plan->pred->has_in && !plan->pred->has_eq && bson_iter_init_value(&it, &plan->pred->in);
        if (many) {
            e->seen = primary_index_create();
            if (e->seen == NULL) {
                return NOSQLITE_ERR_OUT_OF_MEMORY;
            }
        }
        for (;;) {
            const BsonValue *v;
            if (many) {
                if (!bson_iter_next(&it)) {
                    break;
                }
                v = &it.value;
            } else {
                v = &plan->pred->eq;
            }
            RecordLocation loc;
            e->stats->keys_examined++;
            if (collection_locate_id(e->c, v, &loc) == NOSQLITE_OK && fetch_and_consider(e, loc) != 0) {
                break;
            }
            if (!many) {
                break;
            }
        }
        return e->rc;
    }
    snprintf(e->stats->index_used, sizeof(e->stats->index_used), "%s", sindex_spec(plan->index)->name);
    const FieldPred *p = plan->pred;
    if (sindex_is_multikey(plan->index) || (p != NULL && p->has_in && !p->has_eq)) {
        e->seen = primary_index_create();
        if (e->seen == NULL) {
            return NOSQLITE_ERR_OUT_OF_MEMORY;
        }
    }
    if (p != NULL && p->has_in && !p->has_eq) {
        BsonIter it;
        bson_iter_init_value(&it, &p->in);
        while (!e->stop && e->rc == NOSQLITE_OK && bson_iter_next(&it)) {
            IndexRange r = {.lo = &it.value, .lo_inclusive = true, .hi = &it.value, .hi_inclusive = true,
                            .bracket_rank = -2};
            sindex_scan(plan->index, &r, false, index_visitor, e, &e->stats->keys_examined);
        }
        return e->rc;
    }
    IndexRange r = {.bracket_rank = -2};
    if (p != NULL && p->has_eq) {
        r.lo = r.hi = &p->eq;
        r.lo_inclusive = r.hi_inclusive = true;
    } else if (p != NULL) {
        if (p->has_lo) {
            r.lo = &p->lo;
            r.lo_inclusive = p->lo_incl;
            r.bracket_rank = bson_type_rank(p->lo.type);
        }
        if (p->has_hi) {
            r.hi = &p->hi;
            r.hi_inclusive = p->hi_incl;
            r.bracket_rank = bson_type_rank(p->hi.type);
        }
    }
    sindex_scan(plan->index, &r, plan->reverse, index_visitor, e, &e->stats->keys_examined);
    return e->rc;
}

/* Calls visit for every matching document, choosing an access path from the
 * filter (and the sort, when given). *sorted tells whether documents came in
 * sort order. */
static int run_query(Collection *c, Matcher *m, const SortSpec *sort, const uint8_t *hint, size_t hint_len,
                     FindStats *stats, bool *sorted, MatchVisitor visit, void *ctx, NsError *err) {
    size_t flen = 0;
    const uint8_t *filter = matcher_filter(m, &flen);
    Preds *ps = calloc(1, sizeof(Preds));
    if (ps == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    BsonValue fv = bson_document_value(filter, flen, false);
    collect_preds(&fv, ps, 0);
    Plan plan;
    int rc = make_plan(c, ps, sort, hint, hint_len, &plan, err);
    if (rc != NOSQLITE_OK) {
        free(ps);
        return rc;
    }
    if (sorted != NULL) {
        *sorted = plan.sorted;
    }
    Exec e = {.c = c, .m = m, .visit = visit, .ctx = ctx, .stats = stats, .rc = NOSQLITE_OK};
    rc = run_plan(&plan, &e);
    primary_index_destroy(e.seen);
    free(ps);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(err, rc);
    }
    if (matcher_failed(m, err)) {
        return NOSQLITE_ERR_BAD_QUERY;
    }
    return NOSQLITE_OK;
}

static int scan_matches(Collection *c, Matcher *m, FindStats *stats, MatchVisitor visit, void *ctx, NsError *err) {
    return run_query(c, m, NULL, NULL, 0, stats, NULL, visit, ctx, err);
}

int collection_for_each(Collection *c, const uint8_t *filter, size_t filter_len, RecordVisitor visit, void *ctx,
                        FindStats *stats, NsError *err) {
    if (c == NULL || visit == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    FindStats local;
    memset(&local, 0, sizeof(local));
    Matcher *m = NULL;
    int rc = matcher_compile(filter, filter_len, &m, err);
    if (rc == NOSQLITE_OK) {
        rc = scan_matches(c, m, stats != NULL ? stats : &local, visit, ctx, err);
    }
    matcher_free(m);
    return rc;
}

/* ---- find --------------------------------------------------------------------- */

typedef struct Collect {
    FindCursor *cur;
    bool sorting;
    BsonDoc *docs;
    size_t ndocs, cap;
    uint64_t memory;
    int64_t skip, limit; /* used when not sorting */
    int64_t matched;
    int rc;
} Collect;

static int collect_visitor(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    (void)loc;
    Collect *k = ctx;
    if (k->sorting) {
        k->memory += len;
        if (k->memory > SORT_MEMORY_LIMIT) {
            k->rc = NOSQLITE_ERR_NO_SPACE;
            return 1;
        }
        if (k->ndocs == k->cap) {
            size_t cap = k->cap ? k->cap * 2 : 64;
            BsonDoc *grown = realloc(k->docs, cap * sizeof(BsonDoc));
            if (grown == NULL) {
                k->rc = NOSQLITE_ERR_OUT_OF_MEMORY;
                return 1;
            }
            k->docs = grown;
            k->cap = cap;
        }
        k->rc = bson_doc_copy(&k->docs[k->ndocs], doc, len);
        if (k->rc != NOSQLITE_OK) {
            return 1;
        }
        k->ndocs++;
        return 0;
    }
    if (k->matched++ < k->skip) {
        return 0;
    }
    k->rc = cursor_add_key(k->cur, doc, len);
    if (k->rc != NOSQLITE_OK) {
        return 1;
    }
    return k->limit > 0 && (int64_t)k->cur->n >= k->limit;
}

/* Decides per document whether results are buffered for an in-memory sort:
 * the plan (known before the first document) may already be sorted. */
typedef struct SortProbe {
    Collect *k;
    bool sort_needed;
    const bool *presorted;
} SortProbe;

static int probe_visitor(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    SortProbe *p = ctx;
    p->k->sorting = p->sort_needed && !*p->presorted;
    return collect_visitor(loc, doc, len, p->k);
}

int collection_find(Collection *c, const FindOptions *opts, FindCursor **out, NsError *err) {
    *out = NULL;
    if (c == NULL || opts == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    if (opts->skip < 0) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, 51024, "BSON field 'skip' value must be >= 0, actual value '%lld'",
                        (long long)opts->skip);
    }
    int64_t limit = opts->limit < 0 ? -opts->limit : opts->limit;

    Matcher *m = NULL;
    SortSpec sort;
    memset(&sort, 0, sizeof(sort));
    FindCursor *cur = calloc(1, sizeof(FindCursor));
    if (cur == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    buf_init(&cur->keys);
    int rc = matcher_compile(opts->filter, opts->filter_len, &m, err);
    if (rc == NOSQLITE_OK) {
        rc = sort_spec_parse(opts->sort, opts->sort_len, &sort, err);
    }
    if (rc == NOSQLITE_OK) {
        rc = projection_compile(opts->projection, opts->projection_len, PROJ_FIND, &cur->proj, err);
    }
    if (rc != NOSQLITE_OK) {
        matcher_free(m);
        sort_spec_free(&sort);
        find_cursor_close(cur);
        return rc;
    }

    /* When an index delivers the documents in sort order, skip and limit
     * apply while scanning and nothing is sorted in memory. */
    bool presorted = false;
    Collect k = {.cur = cur, .sorting = false, .skip = opts->skip, .limit = limit};
    SortProbe probe = {.k = &k, .sort_needed = sort.n > 0 || sort.natural == -1, .presorted = &presorted};
    rc = run_query(c, m, sort.n > 0 ? &sort : NULL, opts->hint, opts->hint_len, &cur->stats, &presorted,
                   probe_visitor, &probe, err);
    if (rc == NOSQLITE_OK && k.rc != NOSQLITE_OK) {
        rc = k.rc == NOSQLITE_ERR_NO_SPACE
                 ? ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_QUERY_EXCEEDED_MEMORY_LIMIT,
                            "Sort exceeded memory limit of %u bytes, but did not opt in to external sorting.",
                            SORT_MEMORY_LIMIT)
                 : ns_error_from_rc(err, k.rc);
    }
    if (rc == NOSQLITE_OK && k.sorting) {
        rc = sort_docs(&sort, k.docs, k.ndocs);
        size_t start = (size_t)(opts->skip < (int64_t)k.ndocs ? opts->skip : (int64_t)k.ndocs);
        size_t end = limit > 0 && start + (size_t)limit < k.ndocs ? start + (size_t)limit : k.ndocs;
        for (size_t i = start; rc == NOSQLITE_OK && i < end; i++) {
            rc = cursor_add_key(cur, k.docs[i].data, k.docs[i].len);
        }
        if (rc != NOSQLITE_OK) {
            ns_error_from_rc(err, rc);
        }
    }
    for (size_t i = 0; i < k.ndocs; i++) {
        bson_doc_free(&k.docs[i]);
    }
    free(k.docs);
    matcher_free(m);
    sort_spec_free(&sort);
    if (rc != NOSQLITE_OK) {
        find_cursor_close(cur);
        return rc;
    }
    *out = cur;
    return NOSQLITE_OK;
}

/* ---- count and distinct --------------------------------------------------------- */

typedef struct CountCtx {
    int64_t skip, limit, matched, counted;
} CountCtx;

static int count_visitor(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    (void)loc;
    (void)doc;
    (void)len;
    CountCtx *k = ctx;
    if (k->matched++ < k->skip) {
        return 0;
    }
    k->counted++;
    return k->limit > 0 && k->counted >= k->limit;
}

int collection_count_matching(Collection *c, const uint8_t *filter, size_t filter_len, int64_t skip, int64_t limit,
                              int64_t *out, NsError *err) {
    if (c == NULL || out == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    *out = 0;
    if (skip < 0) {
        skip = 0;
    }
    if (limit < 0) {
        limit = -limit;
    }
    Matcher *m = NULL;
    int rc = matcher_compile(filter, filter_len, &m, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (matcher_is_empty(m)) {
        int64_t total = (int64_t)collection_count(c) - skip;
        if (total < 0) {
            total = 0;
        }
        *out = limit > 0 && total > limit ? limit : total;
        matcher_free(m);
        return NOSQLITE_OK;
    }
    FindStats stats;
    memset(&stats, 0, sizeof(stats));
    CountCtx k = {.skip = skip, .limit = limit};
    rc = scan_matches(c, m, &stats, count_visitor, &k, err);
    matcher_free(m);
    if (rc == NOSQLITE_OK) {
        *out = k.counted;
    }
    return rc;
}

typedef struct DistinctCtx {
    const char *key;
    size_t key_len;
    PrimaryIndex *seen; /* used as a hash set of canonical keys */
    Buf key_buf;
    BsonBuilder out;
    int rc;
} DistinctCtx;

static bool distinct_value(const BsonValue *v, bool from_array, void *ctx) {
    DistinctCtx *d = ctx;
    (void)from_array;
    if (v == NULL || v->type == BSON_TYPE_ARRAY) {
        return false; /* missing values are skipped; arrays contribute their elements */
    }
    buf_clear(&d->key_buf);
    if (!bson_key_append(&d->key_buf, v)) {
        d->rc = NOSQLITE_ERR_OUT_OF_MEMORY;
        return true;
    }
    if (primary_index_get(d->seen, d->key_buf.data, d->key_buf.len, NULL) == NOSQLITE_OK) {
        return false;
    }
    RecordLocation none = {0, 0};
    d->rc = primary_index_put(d->seen, d->key_buf.data, d->key_buf.len, none);
    bson_append_value(&d->out, NULL, v);
    return d->rc != NOSQLITE_OK;
}

static int distinct_visitor(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    (void)loc;
    DistinctCtx *d = ctx;
    path_any(doc, len, d->key, d->key_len, 0, distinct_value, d);
    return d->rc != NOSQLITE_OK || bson_builder_error(&d->out) != NOSQLITE_OK;
}

int collection_distinct(Collection *c, const char *key, const uint8_t *filter, size_t filter_len, BsonDoc *out,
                        NsError *err) {
    if (c == NULL || key == NULL || out == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    if (key[0] == '\0' || key[0] == '$') {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_BAD_VALUE, "invalid distinct key: '%s'", key);
    }
    Matcher *m = NULL;
    int rc = matcher_compile(filter, filter_len, &m, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    DistinctCtx d = {.key = key, .key_len = strlen(key), .rc = NOSQLITE_OK};
    d.seen = primary_index_create();
    if (d.seen == NULL) {
        matcher_free(m);
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    buf_init(&d.key_buf);
    bson_builder_init_max(&d.out, BSON_MAX_DOC_SIZE);
    d.out.is_array[0] = 1;
    FindStats stats;
    memset(&stats, 0, sizeof(stats));
    rc = scan_matches(c, m, &stats, distinct_visitor, &d, err);
    if (rc == NOSQLITE_OK && d.rc != NOSQLITE_OK) {
        rc = ns_error_from_rc(err, d.rc);
    }
    if (rc == NOSQLITE_OK) {
        rc = bson_builder_finish(&d.out, out);
        if (rc == NOSQLITE_ERR_DOC_TOO_LARGE) {
            ns_error(err, rc, 17217, "distinct too big, 16mb cap");
        } else if (rc != NOSQLITE_OK) {
            ns_error_from_rc(err, rc);
        }
    }
    bson_builder_free(&d.out);
    buf_free(&d.key_buf);
    primary_index_destroy(d.seen);
    matcher_free(m);
    return rc;
}

/* ---- writes ---------------------------------------------------------------------- */

typedef struct LocList {
    RecordLocation *locs;
    size_t n, cap;
    size_t max; /* 0 = unlimited */
    int rc;
} LocList;

static int collect_location(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    (void)doc;
    (void)len;
    LocList *l = ctx;
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 32;
        RecordLocation *grown = realloc(l->locs, cap * sizeof(RecordLocation));
        if (grown == NULL) {
            l->rc = NOSQLITE_ERR_OUT_OF_MEMORY;
            return 1;
        }
        l->locs = grown;
        l->cap = cap;
    }
    l->locs[l->n++] = loc;
    return l->max > 0 && l->n >= l->max;
}

/* Locations of the matching documents, collected before anything changes. */
static int matching_locations(Collection *c, Matcher *m, size_t max, LocList *out, NsError *err) {
    memset(out, 0, sizeof(*out));
    out->max = max;
    FindStats stats;
    memset(&stats, 0, sizeof(stats));
    int rc = scan_matches(c, m, &stats, collect_location, out, err);
    if (rc == NOSQLITE_OK && out->rc != NOSQLITE_OK) {
        rc = ns_error_from_rc(err, out->rc);
    }
    if (rc != NOSQLITE_OK) {
        free(out->locs);
        out->locs = NULL;
    }
    return rc;
}

/* Equality fields of a filter ({a: 1, "b.c": 2, $and: [{d: 3}]}) appended
 * as $set entries, used to build the document an upsert inserts. */
static void equality_fields(const BsonValue *filter, BsonBuilder *set, int depth) {
    if (depth > 32) {
        return;
    }
    BsonIter it;
    bson_iter_init_value(&it, filter);
    while (bson_iter_next(&it)) {
        if (it.key[0] == '$') {
            if (strcmp(it.key, "$and") == 0 && it.value.type == BSON_TYPE_ARRAY) {
                BsonIter el;
                bson_iter_init_value(&el, &it.value);
                while (bson_iter_next(&el)) {
                    if (el.value.type == BSON_TYPE_DOCUMENT) {
                        equality_fields(&el.value, set, depth + 1);
                    }
                }
            }
            continue;
        }
        if (it.value.type == BSON_TYPE_REGEX) {
            continue;
        }
        if (it.value.type == BSON_TYPE_DOCUMENT) {
            const char *first = bson_first_key(it.value.v.doc.data, it.value.v.doc.len);
            if (first != NULL && first[0] == '$') {
                BsonValue eq;
                if (bson_count_keys(it.value.v.doc.data, it.value.v.doc.len) == 1 &&
                    bson_find(it.value.v.doc.data, it.value.v.doc.len, "$eq", &eq)) {
                    bson_append_value_n(set, it.key, it.key_len, &eq);
                }
                continue;
            }
        }
        bson_append_value_n(set, it.key, it.key_len, &it.value);
    }
}

/* The document an upsert inserts: query equality fields + the update. */
static int upsert_document(const uint8_t *filter, size_t filter_len, const Update *u, BsonDoc *out, NsError *err) {
    static const uint8_t empty[5] = {5, 0, 0, 0, 0};
    BsonDoc base = {0};
    int rc;
    BsonBuilder b;
    bson_builder_init(&b);
    if (update_is_replacement(u)) {
        /* Only the _id of the query is kept for replacements. */
        BsonValue id;
        if (filter != NULL && bson_find(filter, filter_len, "_id", &id) && id.type != BSON_TYPE_DOCUMENT &&
            id.type != BSON_TYPE_REGEX) {
            bson_append_value(&b, "_id", &id);
        }
        rc = bson_builder_finish(&b, &base);
    } else {
        bson_begin_document(&b, "$set");
        if (filter != NULL) {
            BsonValue fv = bson_document_value(filter, filter_len, false);
            equality_fields(&fv, &b, 0);
        }
        bson_end(&b);
        BsonDoc set_spec = {0};
        rc = bson_builder_finish(&b, &set_spec);
        Update *eq = NULL;
        if (rc == NOSQLITE_OK) {
            rc = update_compile(set_spec.data, set_spec.len, &eq, err);
        }
        if (rc == NOSQLITE_OK) {
            rc = update_apply(eq, empty, sizeof(empty), true, &base, err);
        }
        update_free(eq);
        bson_doc_free(&set_spec);
    }
    bson_builder_free(&b);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(err, rc);
    }
    rc = update_apply(u, base.data, base.len, true, out, err);
    bson_doc_free(&base);
    return rc;
}

static int insert_upsert(Collection *c, const uint8_t *filter, size_t filter_len, const Update *u, BsonDoc *inserted,
                         BsonDoc *id_out, NsError *err) {
    BsonDoc doc = {0};
    int rc = upsert_document(filter, filter_len, u, &doc, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    BsonDoc id = {0};
    rc = collection_insert(c, doc.data, doc.len, &id, err);
    if (rc == NOSQLITE_OK && inserted != NULL) {
        /* Read it back: collection_insert may have added _id and reordered. */
        BsonValue idv;
        bson_find(id.data, id.len, "_id", &idv);
        rc = collection_find_by_id(c, &idv, inserted);
    }
    bson_doc_free(&doc);
    if (rc == NOSQLITE_OK && id_out != NULL) {
        *id_out = id;
    } else {
        bson_doc_free(&id);
    }
    return rc;
}

/* Applies the update to the document at loc. *changed is false when the
 * result is byte-for-byte the same document. */
static int update_one(Collection *c, RecordLocation loc, const Update *u, bool *changed, BsonDoc *before,
                      BsonDoc *after, NsError *err) {
    BsonDoc old = {0}, next = {0};
    int rc = collection_read(c, loc, &old);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(err, rc);
    }
    rc = update_apply(u, old.data, old.len, false, &next, err);
    if (rc == NOSQLITE_OK) {
        *changed = next.len != old.len || memcmp(next.data, old.data, old.len) != 0;
        if (*changed) {
            rc = collection_replace(c, &loc, next.data, next.len, err);
        }
    }
    if (rc == NOSQLITE_OK && before != NULL) {
        *before = old;
        old.data = NULL;
    }
    if (rc == NOSQLITE_OK && after != NULL) {
        *after = next;
        next.data = NULL;
    }
    bson_doc_free(&old);
    bson_doc_free(&next);
    return rc;
}

int collection_update(Collection *c, const uint8_t *filter, size_t filter_len, const uint8_t *update,
                      size_t update_len, bool multi, bool upsert, UpdateResult *out, NsError *err) {
    memset(out, 0, sizeof(*out));
    if (c == NULL || update == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    Matcher *m = NULL;
    Update *u = NULL;
    int rc = matcher_compile(filter, filter_len, &m, err);
    if (rc == NOSQLITE_OK) {
        rc = update_compile(update, update_len, &u, err);
    }
    if (rc == NOSQLITE_OK && multi && update_is_replacement(u)) {
        rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_FAILED_TO_PARSE,
                      "multi update is not supported for replacement-style update");
    }
    LocList locs = {0};
    if (rc == NOSQLITE_OK) {
        rc = matching_locations(c, m, multi ? 0 : 1, &locs, err);
    }
    for (size_t i = 0; rc == NOSQLITE_OK && i < locs.n; i++) {
        bool changed = false;
        rc = update_one(c, locs.locs[i], u, &changed, NULL, NULL, err);
        if (rc == NOSQLITE_OK) {
            out->matched++;
            out->modified += changed ? 1 : 0;
        }
    }
    if (rc == NOSQLITE_OK && locs.n == 0 && upsert) {
        rc = insert_upsert(c, filter, filter_len, u, NULL, &out->upserted_id, err);
        out->upserted = rc == NOSQLITE_OK;
    }
    free(locs.locs);
    update_free(u);
    matcher_free(m);
    return rc;
}

void update_result_free(UpdateResult *r) {
    if (r != NULL) {
        bson_doc_free(&r->upserted_id);
    }
}

int collection_delete(Collection *c, const uint8_t *filter, size_t filter_len, int64_t limit, int64_t *deleted,
                      NsError *err) {
    *deleted = 0;
    if (c == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    if (limit != 0 && limit != 1) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_FAILED_TO_PARSE,
                        "The limit field in delete objects must be 0 or 1. Got %lld", (long long)limit);
    }
    Matcher *m = NULL;
    int rc = matcher_compile(filter, filter_len, &m, err);
    LocList locs = {0};
    if (rc == NOSQLITE_OK) {
        rc = matching_locations(c, m, (size_t)limit, &locs, err);
    }
    for (size_t i = 0; rc == NOSQLITE_OK && i < locs.n; i++) {
        rc = collection_remove(c, locs.locs[i]);
        if (rc == NOSQLITE_OK) {
            (*deleted)++;
        } else {
            ns_error_from_rc(err, rc);
        }
    }
    free(locs.locs);
    matcher_free(m);
    return rc;
}

typedef struct FirstMatch {
    const SortSpec *sort;
    bool found;
    RecordLocation loc;
    BsonDoc best; /* only with a sort */
    int rc;
} FirstMatch;

static int first_match_visitor(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    FirstMatch *f = ctx;
    if (f->sort->n == 0) {
        f->found = true;
        f->loc = loc;
        return 1;
    }
    if (!f->found || sort_compare_docs(f->sort, doc, len, f->best.data, f->best.len) < 0) {
        bson_doc_free(&f->best);
        f->rc = bson_doc_copy(&f->best, doc, len);
        f->found = true;
        f->loc = loc;
        return f->rc != NOSQLITE_OK;
    }
    return 0;
}

static int project(const Projection *p, BsonDoc *doc, NsError *err) {
    if (p == NULL || doc->data == NULL) {
        return NOSQLITE_OK;
    }
    BsonDoc out = {0};
    int rc = projection_apply(p, doc->data, doc->len, &out, err);
    bson_doc_free(doc);
    if (rc == NOSQLITE_OK) {
        *doc = out;
    }
    return rc;
}

int collection_find_and_modify(Collection *c, const FindAndModifyOptions *o, FindAndModifyResult *out,
                               NsError *err) {
    memset(out, 0, sizeof(*out));
    if (c == NULL || o == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    if (o->remove && o->update != NULL) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_FAILED_TO_PARSE, "Cannot specify both an update and remove=true");
    }
    if (!o->remove && o->update == NULL) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_FAILED_TO_PARSE, "Either an update or remove=true must be specified");
    }
    if (o->remove && (o->upsert || o->return_new)) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_FAILED_TO_PARSE,
                        "Cannot specify both upsert=true and remove=true, or new=true and remove=true");
    }
    Matcher *m = NULL;
    Update *u = NULL;
    Projection *p = NULL;
    SortSpec sort;
    memset(&sort, 0, sizeof(sort));
    int rc = matcher_compile(o->query, o->query_len, &m, err);
    if (rc == NOSQLITE_OK) {
        rc = sort_spec_parse(o->sort, o->sort_len, &sort, err);
    }
    if (rc == NOSQLITE_OK && o->update != NULL) {
        rc = update_compile(o->update, o->update_len, &u, err);
    }
    if (rc == NOSQLITE_OK) {
        rc = projection_compile(o->fields, o->fields_len, PROJ_FIND, &p, err);
    }
    FirstMatch f = {.sort = &sort};
    if (rc == NOSQLITE_OK) {
        FindStats stats;
        memset(&stats, 0, sizeof(stats));
        rc = scan_matches(c, m, &stats, first_match_visitor, &f, err);
        if (rc == NOSQLITE_OK && f.rc != NOSQLITE_OK) {
            rc = ns_error_from_rc(err, f.rc);
        }
    }
    if (rc == NOSQLITE_OK && f.found) {
        out->n = 1;
        if (o->remove) {
            rc = collection_read(c, f.loc, &out->value);
            if (rc == NOSQLITE_OK) {
                rc = collection_remove(c, f.loc);
            }
            if (rc != NOSQLITE_OK) {
                ns_error_from_rc(err, rc);
            }
        } else {
            bool changed = false;
            BsonDoc before = {0}, after = {0};
            rc = update_one(c, f.loc, u, &changed, &before, &after, err);
            out->updated_existing = rc == NOSQLITE_OK;
            if (o->return_new) {
                out->value = after;
                bson_doc_free(&before);
            } else {
                out->value = before;
                bson_doc_free(&after);
            }
        }
    } else if (rc == NOSQLITE_OK && o->upsert) {
        BsonDoc inserted = {0};
        rc = insert_upsert(c, o->query, o->query_len, u, &inserted, &out->upserted_id, err);
        if (rc == NOSQLITE_OK) {
            out->n = 1;
            out->upserted = true;
            if (o->return_new) {
                out->value = inserted;
            } else {
                bson_doc_free(&inserted);
            }
        }
    }
    if (rc == NOSQLITE_OK) {
        rc = project(p, &out->value, err);
    }
    if (rc != NOSQLITE_OK) {
        find_and_modify_result_free(out);
    }
    bson_doc_free(&f.best);
    sort_spec_free(&sort);
    projection_free(p);
    update_free(u);
    matcher_free(m);
    return rc;
}

void find_and_modify_result_free(FindAndModifyResult *r) {
    if (r != NULL) {
        bson_doc_free(&r->value);
        bson_doc_free(&r->upserted_id);
    }
}