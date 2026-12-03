#include "path.h"

#include <string.h>

typedef struct Walk {
    const char *path;
    size_t len;
    int flags;
    PathFn fn;
    void *ctx;
    size_t calls; /* fn invocations so far, to detect "nothing reached" */
} Walk;

bool path_is_index(const char *s, size_t len, uint32_t *out) {
    if (len == 0 || len > 9 || (len > 1 && s[0] == '0')) {
        return false;
    }
    uint32_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        v = v * 10 + (uint32_t)(s[i] - '0');
    }
    if (out != NULL) {
        *out = v;
    }
    return true;
}

static bool call(Walk *w, const BsonValue *v, bool from_array) {
    w->calls++;
    return w->fn(v, from_array, w->ctx);
}

/* Next component starting at `pos`: [pos, end). */
static size_t component_end(const Walk *w, size_t pos) {
    const char *dot = memchr(w->path + pos, '.', w->len - pos);
    return dot != NULL ? (size_t)(dot - w->path) : w->len;
}

static bool visit_value(Walk *w, const BsonValue *v, size_t next_pos);

static bool leaf(Walk *w, const BsonValue *v) {
    if (v->type == BSON_TYPE_ARRAY && !(w->flags & PATH_NO_LEAF_EXPANSION)) {
        BsonIter it;
        if (bson_iter_init_value(&it, v)) {
            while (bson_iter_next(&it)) {
                if (call(w, &it.value, true)) {
                    return true;
                }
            }
        }
    }
    return call(w, v, false);
}

/* Looks up the component at `pos` inside a document. */
static bool visit_doc(Walk *w, const BsonValue *doc, size_t pos) {
    size_t end = component_end(w, pos);
    BsonValue field;
    if (!bson_find_n(doc->v.doc.data, doc->v.doc.len, w->path + pos, end - pos, &field)) {
        return call(w, NULL, false);
    }
    return visit_value(w, &field, end < w->len ? end + 1 : w->len + 1);
}

/* `v` is the value reached so far; `next_pos` is where the remaining path
 * starts (> len when the path is exhausted). */
static bool visit_value(Walk *w, const BsonValue *v, size_t next_pos) {
    if (next_pos > w->len) {
        return leaf(w, v);
    }
    if (v->type == BSON_TYPE_DOCUMENT) {
        return visit_doc(w, v, next_pos);
    }
    if (v->type != BSON_TYPE_ARRAY) {
        return call(w, NULL, false); /* a scalar cannot have sub-fields */
    }
    size_t before = w->calls;
    size_t end = component_end(w, next_pos);
    uint32_t index;
    BsonIter it;
    if (path_is_index(w->path + next_pos, end - next_pos, &index) && bson_iter_init_value(&it, v)) {
        uint32_t i = 0;
        while (bson_iter_next(&it)) {
            if (i++ == index) {
                if (visit_value(w, &it.value, end < w->len ? end + 1 : w->len + 1)) {
                    return true;
                }
                break;
            }
        }
    }
    if (bson_iter_init_value(&it, v)) {
        while (bson_iter_next(&it)) {
            if (it.value.type == BSON_TYPE_DOCUMENT && visit_doc(w, &it.value, next_pos)) {
                return true;
            }
        }
    }
    if (w->calls == before) {
        return call(w, NULL, false);
    }
    return false;
}

bool path_any_value(const BsonValue *container, const char *path, size_t path_len, int flags, PathFn fn,
                    void *ctx) {
    Walk w = {.path = path, .len = path_len, .flags = flags, .fn = fn, .ctx = ctx, .calls = 0};
    if (container->type != BSON_TYPE_DOCUMENT && container->type != BSON_TYPE_ARRAY) {
        return call(&w, NULL, false);
    }
    if (container->type == BSON_TYPE_ARRAY) {
        return visit_value(&w, container, 0);
    }
    return visit_doc(&w, container, 0);
}

bool path_any(const uint8_t *doc, size_t len, const char *path, size_t path_len, int flags, PathFn fn, void *ctx) {
    BsonValue root = bson_document_value(doc, len, false);
    return path_any_value(&root, path, path_len, flags, fn, ctx);
}
