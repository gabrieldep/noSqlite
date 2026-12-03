#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../errors/storage_error.h"
#include "server_internal.h"

static char *dup_str(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p != NULL) {
        memcpy(p, s, n);
    }
    return p;
}

void cursors_init(CursorTable *t, size_t max, int64_t timeout_ms) {
    memset(t, 0, sizeof(*t));
    t->max = max;
    t->timeout_ms = timeout_ms;
    if (plat_random_bytes(&t->rng, sizeof(t->rng)) != NOSQLITE_OK || t->rng == 0) {
        t->rng = (uint64_t)plat_time_now_ms() | 1u;
    }
}

ServerCursor *cursor_new(CursorKind kind, const char *db, const char *coll, const char *ns) {
    ServerCursor *c = calloc(1, sizeof(ServerCursor));
    if (c == NULL) {
        return NULL;
    }
    c->kind = kind;
    snprintf(c->db, sizeof(c->db), "%s", db);
    c->coll = dup_str(coll);
    c->ns = dup_str(ns);
    if (c->coll == NULL || c->ns == NULL) {
        cursor_free(c);
        return NULL;
    }
    c->last_used_ms = plat_monotonic_ms();
    return c;
}

void cursor_free(ServerCursor *c) {
    if (c == NULL) {
        return;
    }
    find_cursor_close(c->find);
    bson_doc_free(&c->pending);
    doclist_free(&c->docs);
    free(c->coll);
    free(c->ns);
    free(c);
}

void cursors_free(CursorTable *t) {
    for (size_t i = 0; i < t->n; i++) {
        cursor_free(t->items[i]);
    }
    free(t->items);
    t->items = NULL;
    t->n = t->cap = 0;
}

static int64_t next_id(CursorTable *t) {
    for (;;) {
        t->rng ^= t->rng << 13;
        t->rng ^= t->rng >> 7;
        t->rng ^= t->rng << 17;
        int64_t id = (int64_t)(t->rng & 0x7FFFFFFFFFFFFFFFULL); /* positive, as mongod's */
        if (id != 0 && cursors_get(t, id) == NULL) {
            return id;
        }
    }
}

int cursors_add(CursorTable *t, ServerCursor *c, NsError *err) {
    cursors_reap(t, plat_monotonic_ms());
    if (t->max > 0 && t->n >= t->max) {
        cursor_free(c);
        return ns_error(err, NOSQLITE_ERR_NO_SPACE, MONGO_OPERATION_FAILED,
                        "too many open cursors (limit %llu); close cursors or raise --max-cursors",
                        (unsigned long long)t->max);
    }
    if (t->n == t->cap) {
        size_t cap = t->cap ? t->cap * 2 : 16;
        ServerCursor **grown = realloc(t->items, cap * sizeof(ServerCursor *));
        if (grown == NULL) {
            cursor_free(c);
            return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        }
        t->items = grown;
        t->cap = cap;
    }
    c->id = next_id(t);
    c->last_used_ms = plat_monotonic_ms();
    t->items[t->n++] = c;
    return NOSQLITE_OK;
}

static void remove_at(CursorTable *t, size_t i) {
    cursor_free(t->items[i]);
    t->items[i] = t->items[t->n - 1];
    t->n--;
}

ServerCursor *cursors_get(CursorTable *t, int64_t id) {
    for (size_t i = 0; i < t->n; i++) {
        if (t->items[i]->id == id) {
            /* An expired cursor is gone even if the periodic reaper has
             * not run yet. */
            if (t->timeout_ms > 0 && plat_monotonic_ms() - t->items[i]->last_used_ms > t->timeout_ms) {
                remove_at(t, i);
                t->timed_out++;
                return NULL;
            }
            return t->items[i];
        }
    }
    return NULL;
}

void cursors_remove(CursorTable *t, int64_t id) {
    for (size_t i = 0; i < t->n; i++) {
        if (t->items[i]->id == id) {
            remove_at(t, i);
            return;
        }
    }
}

void cursors_reap(CursorTable *t, int64_t now_ms) {
    if (t->timeout_ms <= 0) {
        return;
    }
    for (size_t i = 0; i < t->n;) {
        if (now_ms - t->items[i]->last_used_ms > t->timeout_ms) {
            remove_at(t, i);
            t->timed_out++;
        } else {
            i++;
        }
    }
}

void cursors_drop_ns(CursorTable *t, const char *db, const char *coll) {
    for (size_t i = 0; i < t->n;) {
        ServerCursor *c = t->items[i];
        if (strcmp(c->db, db) == 0 && (coll == NULL || strcmp(c->coll, coll) == 0)) {
            remove_at(t, i);
        } else {
            i++;
        }
    }
}
