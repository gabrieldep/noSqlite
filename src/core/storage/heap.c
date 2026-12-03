#include "heap.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "../../errors/storage_error.h"
#include "../util/bytes.h"
#include "page_allocator.h"
#include "slotted_page.h"

#define OVERFLOW_DATA_OFFSET ((size_t)sizeof(PageHeader))

static Page *fetch(BufferPool *pool, uint32_t page_id, int *err) {
    int e = NOSQLITE_OK;
    Page *p = buffer_pool_fetch(pool, page_id, &e);
    if (p == NULL) {
        *err = e != NOSQLITE_OK ? e : NOSQLITE_ERR_PAGE_NOT_FOUND;
    }
    return p;
}

static uint32_t overflow_pages_for(size_t total) {
    return (uint32_t)((total + HEAP_OVERFLOW_CAPACITY - 1) / HEAP_OVERFLOW_CAPACITY);
}

/* ---- overflow chains ------------------------------------------------------ */

/* Frees an overflow chain that holds `total` payload bytes. */
static int free_chain(Heap *h, uint32_t first, size_t total) {
    uint32_t expected = overflow_pages_for(total);
    uint32_t id = first;
    uint32_t n = 0;
    while (id != 0) {
        if (++n > expected) {
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }
        int rc = NOSQLITE_OK;
        Page *p = fetch(h->pool, id, &rc);
        if (p == NULL) {
            return rc;
        }
        const PageHeader *ph = page_get_header_const(p);
        if (ph->page_type != PAGE_TYPE_OVERFLOW || ph->collection_id != h->owner) {
            buffer_pool_unpin(h->pool, id, 0);
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }
        uint32_t next = ph->next_page_id;
        buffer_pool_unpin(h->pool, id, 0);
        rc = page_allocator_free_page(h->pool, id);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
        if (h->page_count > 0) {
            h->page_count--;
        }
        id = next;
    }
    return NOSQLITE_OK;
}

/* Writes `len` bytes into a new chain of overflow pages, one page pinned at a
 * time. On failure everything allocated so far is released. */
static int write_chain(Heap *h, const uint8_t *data, size_t len, uint32_t *out_first) {
    uint32_t first = 0, prev = 0;
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off < (size_t)HEAP_OVERFLOW_CAPACITY ? len - off : (size_t)HEAP_OVERFLOW_CAPACITY;
        uint32_t id = 0;
        int rc = NOSQLITE_OK;
        Page *p = page_allocator_new_page(h->pool, &id, &rc);
        if (p == NULL) {
            if (first != 0) {
                free_chain(h, first, off);
            }
            return rc != NOSQLITE_OK ? rc : NOSQLITE_ERR_OUT_OF_MEMORY;
        }
        PageHeader *ph = page_get_header(p);
        ph->page_type = PAGE_TYPE_OVERFLOW;
        ph->flags = 0;
        ph->collection_id = h->owner;
        ph->next_page_id = 0;
        ph->slot_count = 0;
        ph->free_space_end = (uint16_t)chunk;
        memcpy(p->bytes + OVERFLOW_DATA_OFFSET, data + off, chunk);
        buffer_pool_unpin(h->pool, id, 1);
        h->page_count++;

        if (prev != 0) {
            Page *pp = fetch(h->pool, prev, &rc);
            if (pp == NULL) {
                free_chain(h, first, off);
                page_allocator_free_page(h->pool, id);
                h->page_count--;
                return rc;
            }
            page_get_header(pp)->next_page_id = id;
            buffer_pool_unpin(h->pool, prev, 1);
        } else {
            first = id;
        }
        prev = id;
        off += chunk;
    }
    *out_first = first;
    return NOSQLITE_OK;
}

static int read_chain(Heap *h, uint32_t first, size_t total, uint8_t **out) {
    uint8_t *buf = malloc(total > 0 ? total : 1);
    if (buf == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    uint32_t expected = overflow_pages_for(total);
    uint32_t id = first, n = 0;
    size_t off = 0;
    int rc = NOSQLITE_OK;
    while (id != 0) {
        if (++n > expected) {
            rc = NOSQLITE_ERR_FILE_CORRUPTED;
            break;
        }
        Page *p = fetch(h->pool, id, &rc);
        if (p == NULL) {
            break;
        }
        const PageHeader *ph = page_get_header_const(p);
        size_t used = ph->free_space_end;
        if (ph->page_type != PAGE_TYPE_OVERFLOW || ph->collection_id != h->owner ||
            used > (size_t)HEAP_OVERFLOW_CAPACITY || off + used > total) {
            buffer_pool_unpin(h->pool, id, 0);
            rc = NOSQLITE_ERR_FILE_CORRUPTED;
            break;
        }
        memcpy(buf + off, p->bytes + OVERFLOW_DATA_OFFSET, used);
        off += used;
        uint32_t next = ph->next_page_id;
        buffer_pool_unpin(h->pool, id, 0);
        id = next;
    }
    if (rc == NOSQLITE_OK && off != total) {
        rc = NOSQLITE_ERR_FILE_CORRUPTED;
    }
    if (rc != NOSQLITE_OK) {
        free(buf);
        return rc;
    }
    *out = buf;
    return NOSQLITE_OK;
}

/* ---- record encoding ------------------------------------------------------- */

typedef struct Encoded {
    uint8_t bytes[SP_MAX_RECORD_SIZE];
    uint16_t len;
    uint32_t chain; /* first overflow page, 0 when inline */
    size_t total;
} Encoded;

static int encode(Heap *h, const uint8_t *data, size_t len, Encoded *e) {
    if (len > HEAP_MAX_RECORD) {
        return NOSQLITE_ERR_DOC_TOO_LARGE;
    }
    e->total = len;
    if (1 + len <= SP_MAX_RECORD_SIZE) {
        e->bytes[0] = HEAP_REC_INLINE;
        if (len > 0) {
            memcpy(e->bytes + 1, data, len);
        }
        e->len = (uint16_t)(1 + len);
        e->chain = 0;
        return NOSQLITE_OK;
    }
    int rc = write_chain(h, data, len, &e->chain);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    e->bytes[0] = HEAP_REC_OVERFLOW;
    put_u32(e->bytes + 1, (uint32_t)len);
    put_u32(e->bytes + 5, e->chain);
    e->len = HEAP_OVERFLOW_STUB_SIZE;
    return NOSQLITE_OK;
}

/* Decodes a slot: inline payload, or the overflow stub. */
static int decode(const uint8_t *rec, uint16_t len, bool *is_overflow, uint32_t *total, uint32_t *first) {
    if (len < 1) {
        return NOSQLITE_ERR_FILE_CORRUPTED;
    }
    if (rec[0] == HEAP_REC_INLINE) {
        *is_overflow = false;
        return NOSQLITE_OK;
    }
    if (rec[0] == HEAP_REC_OVERFLOW && len == HEAP_OVERFLOW_STUB_SIZE) {
        *is_overflow = true;
        *total = get_u32(rec + 1);
        *first = get_u32(rec + 5);
        if (*first == 0 || *total > HEAP_MAX_RECORD) {
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }
        return NOSQLITE_OK;
    }
    return NOSQLITE_ERR_FILE_CORRUPTED;
}

/* ---- chain of slotted pages ------------------------------------------------- */

static bool page_belongs(const Heap *h, const Page *p) {
    const PageHeader *ph = page_get_header_const(p);
    return ph->page_type == h->page_type && ph->collection_id == h->owner && sp_validate(p);
}

static int insert_into_page(Heap *h, uint32_t page_id, const Encoded *e, uint16_t *out_slot) {
    int rc = NOSQLITE_OK;
    Page *p = fetch(h->pool, page_id, &rc);
    if (p == NULL) {
        return rc;
    }
    if (!page_belongs(h, p)) {
        buffer_pool_unpin(h->pool, page_id, 0);
        return NOSQLITE_ERR_FILE_CORRUPTED;
    }
    rc = sp_insert(p, e->bytes, e->len, out_slot);
    buffer_pool_unpin(h->pool, page_id, rc == NOSQLITE_OK);
    return rc;
}

static int insert_into_new_page(Heap *h, const Encoded *e, uint32_t *out_page, uint16_t *out_slot) {
    int rc = NOSQLITE_OK;
    uint32_t id = 0;
    Page *p = page_allocator_new_page(h->pool, &id, &rc);
    if (p == NULL) {
        return rc != NOSQLITE_OK ? rc : NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    sp_init(p, h->page_type, h->owner);
    rc = sp_insert(p, e->bytes, e->len, out_slot);
    buffer_pool_unpin(h->pool, id, 1);
    if (rc != NOSQLITE_OK) {
        page_allocator_free_page(h->pool, id);
        return rc;
    }
    Page *tail = fetch(h->pool, h->tail_page, &rc);
    if (tail == NULL) {
        page_allocator_free_page(h->pool, id);
        return rc;
    }
    page_get_header(tail)->next_page_id = id;
    buffer_pool_unpin(h->pool, h->tail_page, 1);
    h->tail_page = id;
    h->page_count++;
    *out_page = id;
    return NOSQLITE_OK;
}

static int place(Heap *h, const Encoded *e, RecordLocation *out) {
    uint32_t page_id = h->hint_page;
    uint16_t slot = 0;
    int rc = insert_into_page(h, page_id, e, &slot);
    if (rc == NOSQLITE_ERR_NO_SPACE && h->tail_page != h->hint_page) {
        page_id = h->tail_page;
        rc = insert_into_page(h, page_id, e, &slot);
    }
    if (rc == NOSQLITE_ERR_NO_SPACE) {
        rc = insert_into_new_page(h, e, &page_id, &slot);
    }
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    h->hint_page = page_id;
    out->page_id = page_id;
    out->slot = slot;
    return NOSQLITE_OK;
}

/* Removes an empty page (never the first one) from the chain and frees it. */
static int unlink_page(Heap *h, uint32_t page_id, uint32_t next_id) {
    uint32_t total_pages = 0;
    int rc = page_allocator_page_count(h->pool, &total_pages);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    uint32_t prev_id = h->first_page;
    uint32_t guard = 0;
    for (;;) {
        Page *prev = fetch(h->pool, prev_id, &rc);
        if (prev == NULL) {
            return rc;
        }
        PageHeader *ph = page_get_header(prev);
        if (ph->next_page_id == page_id) {
            ph->next_page_id = next_id;
            buffer_pool_unpin(h->pool, prev_id, 1);
            break;
        }
        uint32_t next = ph->next_page_id;
        buffer_pool_unpin(h->pool, prev_id, 0);
        if (next == 0 || ++guard > total_pages) {
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }
        prev_id = next;
    }
    if (h->tail_page == page_id) {
        h->tail_page = prev_id;
    }
    if (h->hint_page == page_id) {
        h->hint_page = h->first_page;
    }
    if (h->page_count > 0) {
        h->page_count--;
    }
    return page_allocator_free_page(h->pool, page_id);
}

/* ---- public API -------------------------------------------------------------- */

int heap_create(BufferPool *pool, uint8_t page_type, uint16_t owner, Heap *out) {
    if (pool == NULL || out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    int rc = NOSQLITE_OK;
    uint32_t id = 0;
    Page *p = page_allocator_new_page(pool, &id, &rc);
    if (p == NULL) {
        return rc != NOSQLITE_OK ? rc : NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    sp_init(p, page_type, owner);
    buffer_pool_unpin(pool, id, 1);
    out->pool = pool;
    out->page_type = page_type;
    out->owner = owner;
    out->first_page = id;
    out->tail_page = id;
    out->hint_page = id;
    out->page_count = 1;
    return NOSQLITE_OK;
}

/* Walks the chain. With `attaching`, recomputes tail and page counts. */
static int walk(Heap *h, HeapVisitor visitor, void *ctx, bool attaching) {
    uint32_t total_pages = 0;
    int rc = page_allocator_page_count(h->pool, &total_pages);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    uint32_t id = h->first_page;
    uint32_t visited = 0;
    bool stop = false;
    if (attaching) {
        h->page_count = 0;
    }
    while (id != 0 && !stop) {
        if (id >= total_pages || ++visited > total_pages) {
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }
        Page *p = fetch(h->pool, id, &rc);
        if (p == NULL) {
            return rc;
        }
        if (!page_belongs(h, p)) {
            buffer_pool_unpin(h->pool, id, 0);
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }
        const PageHeader *ph = page_get_header_const(p);
        uint16_t slots = ph->slot_count;
        uint32_t next = ph->next_page_id;
        if (attaching) {
            h->page_count++;
            h->tail_page = id;
        }
        for (uint16_t slot = 0; slot < slots && !stop; slot++) {
            const uint8_t *rec;
            uint16_t len;
            if (sp_get(p, slot, &rec, &len) != NOSQLITE_OK) {
                continue; /* deleted */
            }
            bool over = false;
            uint32_t total = 0, first = 0;
            rc = decode(rec, len, &over, &total, &first);
            if (rc != NOSQLITE_OK) {
                buffer_pool_unpin(h->pool, id, 0);
                return rc;
            }
            if (attaching && over) {
                h->page_count += overflow_pages_for(total);
            }
            if (visitor == NULL) {
                continue;
            }
            RecordLocation loc = {.page_id = id, .slot = slot};
            if (!over) {
                stop = visitor(loc, rec + 1, (size_t)len - 1, ctx) != 0;
            } else {
                uint8_t *data = NULL;
                rc = read_chain(h, first, total, &data);
                if (rc != NOSQLITE_OK) {
                    buffer_pool_unpin(h->pool, id, 0);
                    return rc;
                }
                stop = visitor(loc, data, total, ctx) != 0;
                free(data);
            }
        }
        buffer_pool_unpin(h->pool, id, 0);
        id = next;
    }
    if (attaching) {
        h->hint_page = h->tail_page;
    }
    return NOSQLITE_OK;
}

int heap_attach(BufferPool *pool, uint8_t page_type, uint16_t owner, uint32_t first_page, HeapVisitor visitor,
                void *ctx, Heap *out) {
    if (pool == NULL || out == NULL || first_page == 0) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    out->pool = pool;
    out->page_type = page_type;
    out->owner = owner;
    out->first_page = first_page;
    out->tail_page = first_page;
    out->hint_page = first_page;
    out->page_count = 0;
    return walk(out, visitor, ctx, true);
}

int heap_insert(Heap *h, const uint8_t *data, size_t len, RecordLocation *out) {
    if (h == NULL || (data == NULL && len > 0) || out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    Encoded *e = malloc(sizeof(Encoded));
    if (e == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    int rc = encode(h, data, len, e);
    if (rc == NOSQLITE_OK) {
        rc = place(h, e, out);
        if (rc != NOSQLITE_OK && e->chain != 0) {
            free_chain(h, e->chain, e->total);
        }
    }
    free(e);
    return rc;
}

int heap_read(Heap *h, RecordLocation loc, uint8_t **out, size_t *out_len) {
    if (h == NULL || out == NULL || out_len == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    int rc = NOSQLITE_OK;
    Page *p = fetch(h->pool, loc.page_id, &rc);
    if (p == NULL) {
        return rc;
    }
    const uint8_t *rec;
    uint16_t len;
    rc = sp_get(p, loc.slot, &rec, &len);
    bool over = false;
    uint32_t total = 0, first = 0;
    if (rc == NOSQLITE_OK) {
        rc = decode(rec, len, &over, &total, &first);
    }
    if (rc == NOSQLITE_OK && !over) {
        uint8_t *copy = malloc(len > 1 ? (size_t)len - 1 : 1);
        if (copy == NULL) {
            rc = NOSQLITE_ERR_OUT_OF_MEMORY;
        } else {
            memcpy(copy, rec + 1, (size_t)len - 1);
            *out = copy;
            *out_len = (size_t)len - 1;
        }
    }
    buffer_pool_unpin(h->pool, loc.page_id, 0);
    if (rc == NOSQLITE_OK && over) {
        rc = read_chain(h, first, total, out);
        if (rc == NOSQLITE_OK) {
            *out_len = total;
        }
    }
    return rc;
}

int heap_delete(Heap *h, RecordLocation loc) {
    if (h == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    int rc = NOSQLITE_OK;
    Page *p = fetch(h->pool, loc.page_id, &rc);
    if (p == NULL) {
        return rc;
    }
    const uint8_t *rec;
    uint16_t len;
    bool over = false;
    uint32_t total = 0, first = 0;
    rc = sp_get(p, loc.slot, &rec, &len);
    if (rc == NOSQLITE_OK) {
        rc = decode(rec, len, &over, &total, &first);
    }
    if (rc == NOSQLITE_OK) {
        rc = sp_delete(p, loc.slot);
    }
    uint16_t live = sp_live_count(p);
    uint32_t next = page_get_header_const(p)->next_page_id;
    buffer_pool_unpin(h->pool, loc.page_id, rc == NOSQLITE_OK);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (over) {
        rc = free_chain(h, first, total);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    if (live == 0 && loc.page_id != h->first_page) {
        return unlink_page(h, loc.page_id, next);
    }
    h->hint_page = loc.page_id;
    return NOSQLITE_OK;
}

int heap_update(Heap *h, RecordLocation *loc, const uint8_t *data, size_t len) {
    if (h == NULL || loc == NULL || (data == NULL && len > 0)) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    int rc = NOSQLITE_OK;
    Page *p = fetch(h->pool, loc->page_id, &rc);
    if (p == NULL) {
        return rc;
    }
    const uint8_t *rec;
    uint16_t rlen;
    bool old_over = false;
    uint32_t old_total = 0, old_first = 0;
    rc = sp_get(p, loc->slot, &rec, &rlen);
    if (rc == NOSQLITE_OK) {
        rc = decode(rec, rlen, &old_over, &old_total, &old_first);
    }
    buffer_pool_unpin(h->pool, loc->page_id, 0);
    if (rc != NOSQLITE_OK) {
        return rc;
    }

    Encoded *e = malloc(sizeof(Encoded));
    if (e == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    rc = encode(h, data, len, e);
    if (rc != NOSQLITE_OK) {
        free(e);
        return rc;
    }
    p = fetch(h->pool, loc->page_id, &rc);
    if (p != NULL) {
        rc = sp_update(p, loc->slot, e->bytes, e->len);
        buffer_pool_unpin(h->pool, loc->page_id, rc == NOSQLITE_OK);
    }
    if (rc == NOSQLITE_OK) {
        free(e);
        return old_over ? free_chain(h, old_first, old_total) : NOSQLITE_OK;
    }
    if (rc != NOSQLITE_ERR_NO_SPACE) {
        if (e->chain != 0) {
            free_chain(h, e->chain, e->total);
        }
        free(e);
        return rc;
    }
    /* Does not fit in its page any more: store it elsewhere, then drop the
     * old copy (which also frees its overflow chain). */
    RecordLocation moved;
    rc = place(h, e, &moved);
    if (rc != NOSQLITE_OK) {
        if (e->chain != 0) {
            free_chain(h, e->chain, e->total);
        }
        free(e);
        return rc;
    }
    free(e);
    rc = heap_delete(h, *loc);
    *loc = moved;
    return rc;
}

int heap_scan(Heap *h, HeapVisitor visitor, void *ctx) {
    if (h == NULL || visitor == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    return walk(h, visitor, ctx, false);
}

int heap_drop(Heap *h) {
    if (h == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    uint32_t total_pages = 0;
    int rc = page_allocator_page_count(h->pool, &total_pages);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    uint32_t id = h->first_page;
    uint32_t visited = 0;
    while (id != 0) {
        if (id >= total_pages || ++visited > total_pages) {
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }
        Page *p = fetch(h->pool, id, &rc);
        if (p == NULL) {
            return rc;
        }
        if (!page_belongs(h, p)) {
            buffer_pool_unpin(h->pool, id, 0);
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }
        const PageHeader *ph = page_get_header_const(p);
        uint16_t slots = ph->slot_count;
        uint32_t next = ph->next_page_id;
        /* Collect the overflow stubs first, then free their chains with the
         * page unpinned. */
        uint32_t *stubs = malloc(((size_t)slots + 1) * 2 * sizeof(uint32_t));
        if (stubs == NULL) {
            buffer_pool_unpin(h->pool, id, 0);
            return NOSQLITE_ERR_OUT_OF_MEMORY;
        }
        size_t nstubs = 0;
        for (uint16_t slot = 0; slot < slots; slot++) {
            const uint8_t *rec;
            uint16_t len;
            if (sp_get(p, slot, &rec, &len) != NOSQLITE_OK) {
                continue;
            }
            bool over = false;
            uint32_t total = 0, first = 0;
            if (decode(rec, len, &over, &total, &first) == NOSQLITE_OK && over) {
                stubs[2 * nstubs] = first;
                stubs[2 * nstubs + 1] = total;
                nstubs++;
            }
        }
        buffer_pool_unpin(h->pool, id, 0);
        for (size_t i = 0; i < nstubs; i++) {
            rc = free_chain(h, stubs[2 * i], stubs[2 * i + 1]);
            if (rc != NOSQLITE_OK) {
                free(stubs);
                return rc;
            }
        }
        free(stubs);
        rc = page_allocator_free_page(h->pool, id);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
        id = next;
    }
    h->page_count = 0;
    h->first_page = h->tail_page = h->hint_page = 0;
    return NOSQLITE_OK;
}
