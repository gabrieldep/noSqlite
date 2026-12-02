#include "database.h"

#include <stdlib.h>
#include <string.h>

#include "../core/index/primary_index.h"
#include "../core/memory/buffer_pool/buffer_pool.h"
#include "../core/storage/page_allocator.h"
#include "../core/storage/page_manager.h"
#include "../core/storage/slotted_page.h"
#include "../core/util/bytes.h"
#include "../errors/storage_error.h"

#define POOL_FRAMES 64

_Static_assert(NOSQLITE_MAX_DOC_SIZE == NOSQLITE_PAGE_SIZE - sizeof(PageHeader) - sizeof(PageSlot),
               "NOSQLITE_MAX_DOC_SIZE must match the slotted page capacity");

struct Collection {
    Database *db;
    char name[NOSQLITE_MAX_COLLECTION_NAME + 1];
    uint16_t id;
    uint32_t first_page;
    uint32_t tail_page;
    uint32_t hint_page; /* page most likely to have free space */
    PrimaryIndex *index;
};

struct Database {
    PageManager *pm;
    BufferPool *pool;
    uint32_t catalog_page;
    uint16_t next_collection_id;
    Collection **collections;
    size_t collection_count;
    size_t collection_cap;
};

/* ---- helpers ---------------------------------------------------------- */

static Page *fetch(BufferPool *pool, uint32_t page_id, int *err) {
    int e = NOSQLITE_OK;
    Page *p = buffer_pool_fetch(pool, page_id, &e);
    if (p == NULL) {
        *err = e != NOSQLITE_OK ? e : NOSQLITE_ERR_PAGE_NOT_FOUND;
    }
    return p;
}

static Page *allocate(BufferPool *pool, uint32_t *page_id, int *err) {
    int e = NOSQLITE_OK;
    Page *p = page_allocator_new_page(pool, page_id, &e);
    if (p == NULL) {
        *err = e != NOSQLITE_OK ? e : NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    return p;
}

static int valid_name(const char *name) {
    if (name == NULL) {
        return 0;
    }
    size_t len = strlen(name);
    if (len == 0 || len > NOSQLITE_MAX_COLLECTION_NAME) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return 0;
        }
    }
    return 1;
}

static void collection_destroy(Collection *c) {
    if (c != NULL) {
        primary_index_destroy(c->index);
        free(c);
    }
}

static int db_add_collection(Database *db, Collection *c) {
    if (db->collection_count == db->collection_cap) {
        size_t cap = db->collection_cap ? db->collection_cap * 2 : 8;
        Collection **grown = realloc(db->collections, cap * sizeof(Collection *));
        if (grown == NULL) {
            return NOSQLITE_ERR_OUT_OF_MEMORY;
        }
        db->collections = grown;
        db->collection_cap = cap;
    }
    db->collections[db->collection_count++] = c;
    return NOSQLITE_OK;
}

static Collection *collection_new(Database *db, const char *name, uint16_t id, uint32_t first_page) {
    Collection *c = calloc(1, sizeof(Collection));
    if (c == NULL) {
        return NULL;
    }
    c->index = primary_index_create();
    if (c->index == NULL) {
        free(c);
        return NULL;
    }
    c->db = db;
    strncpy(c->name, name, NOSQLITE_MAX_COLLECTION_NAME);
    c->id = id;
    c->first_page = first_page;
    c->tail_page = first_page;
    c->hint_page = first_page;
    return c;
}

/* Walks the page chain of a collection, rebuilding the index and the tail. */
static int collection_load(Collection *c) {
    BufferPool *pool = c->db->pool;
    uint32_t page_count = 0;
    int rc = page_allocator_page_count(pool, &page_count);
    if (rc != NOSQLITE_OK) {
        return rc;
    }

    uint32_t page_id = c->first_page;
    uint32_t visited = 0;
    while (1) {
        if (page_id == 0 || page_id >= page_count || ++visited > page_count) {
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }
        Page *page = fetch(pool, page_id, &rc);
        if (page == NULL) {
            return rc;
        }
        const PageHeader *h = page_get_header_const(page);
        if (h->page_type != PAGE_TYPE_DATA || h->collection_id != c->id || !sp_validate(page)) {
            buffer_pool_unpin(pool, page_id, 0);
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }

        for (uint16_t slot = 0; slot < h->slot_count; slot++) {
            const uint8_t *data;
            uint16_t len;
            if (sp_get(page, slot, &data, &len) != NOSQLITE_OK) {
                continue; /* deleted slot */
            }
            Uuid id;
            if (doc_get_id(data, len, &id) != NOSQLITE_OK) {
                buffer_pool_unpin(pool, page_id, 0);
                return NOSQLITE_ERR_FILE_CORRUPTED;
            }
            RecordLocation loc = {.page_id = page_id, .slot = slot};
            rc = primary_index_put(c->index, &id, loc);
            if (rc != NOSQLITE_OK) {
                buffer_pool_unpin(pool, page_id, 0);
                return rc;
            }
        }

        uint32_t next = h->next_page_id;
        buffer_pool_unpin(pool, page_id, 0);
        c->tail_page = page_id;
        if (next == 0) {
            break;
        }
        page_id = next;
    }
    c->hint_page = c->tail_page;
    return NOSQLITE_OK;
}

/* Catalog record: u16 collection id | u32 first page | name (NUL-terminated) */
static int catalog_load(Database *db) {
    int rc;
    Page *page = fetch(db->pool, db->catalog_page, &rc);
    if (page == NULL) {
        return rc;
    }
    const PageHeader *h = page_get_header_const(page);
    if (h->page_type != PAGE_TYPE_CATALOG || !sp_validate(page)) {
        buffer_pool_unpin(db->pool, db->catalog_page, 0);
        return NOSQLITE_ERR_FILE_CORRUPTED;
    }

    rc = NOSQLITE_OK;
    for (uint16_t slot = 0; slot < h->slot_count && rc == NOSQLITE_OK; slot++) {
        const uint8_t *data;
        uint16_t len;
        if (sp_get(page, slot, &data, &len) != NOSQLITE_OK) {
            continue;
        }
        if (len < 8 || data[len - 1] != 0) {
            rc = NOSQLITE_ERR_FILE_CORRUPTED;
            break;
        }
        const char *name = (const char *)(data + 6);
        if (!valid_name(name) || strlen(name) != (size_t)len - 7) {
            rc = NOSQLITE_ERR_FILE_CORRUPTED;
            break;
        }
        uint16_t id = get_u16(data);
        uint32_t first = get_u32(data + 2);
        Collection *c = collection_new(db, name, id, first);
        if (c == NULL) {
            rc = NOSQLITE_ERR_OUT_OF_MEMORY;
            break;
        }
        rc = db_add_collection(db, c);
        if (rc != NOSQLITE_OK) {
            collection_destroy(c);
            break;
        }
        if (id >= db->next_collection_id) {
            db->next_collection_id = (uint16_t)(id + 1);
        }
    }
    buffer_pool_unpin(db->pool, db->catalog_page, 0);
    return rc;
}

/* ---- database --------------------------------------------------------- */

int db_open(const char *path, Database **out) {
    if (path == NULL || out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;

    Database *db = calloc(1, sizeof(Database));
    if (db == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    db->next_collection_id = 1;

    int rc = NOSQLITE_OK;
    db->pm = page_manager_create(path);
    if (db->pm == NULL) {
        rc = NOSQLITE_ERR_DISK_READ_FAILURE;
        goto fail;
    }
    db->pool = buffer_pool_create(POOL_FRAMES, db->pm);
    if (db->pool == NULL) {
        rc = NOSQLITE_ERR_OUT_OF_MEMORY;
        goto fail;
    }

    rc = page_allocator_init(db->pool);
    if (rc != NOSQLITE_OK) {
        goto fail;
    }

    rc = page_allocator_get_catalog_page(db->pool, &db->catalog_page);
    if (rc != NOSQLITE_OK) {
        goto fail;
    }
    if (db->catalog_page == 0) {
        uint32_t id;
        Page *page = allocate(db->pool, &id, &rc);
        if (page == NULL) {
            goto fail;
        }
        sp_init(page, PAGE_TYPE_CATALOG, 0);
        buffer_pool_unpin(db->pool, id, 1);
        rc = page_allocator_set_catalog_page(db->pool, id);
        if (rc != NOSQLITE_OK) {
            goto fail;
        }
        db->catalog_page = id;
    }

    rc = catalog_load(db);
    if (rc != NOSQLITE_OK) {
        goto fail;
    }
    for (size_t i = 0; i < db->collection_count; i++) {
        rc = collection_load(db->collections[i]);
        if (rc != NOSQLITE_OK) {
            goto fail;
        }
    }

    rc = buffer_pool_flush_all_pages(db->pool);
    if (rc != NOSQLITE_OK) {
        goto fail;
    }
    *out = db;
    return NOSQLITE_OK;

fail:
    db_close(db);
    return rc;
}

void db_close(Database *db) {
    if (db == NULL) {
        return;
    }
    for (size_t i = 0; i < db->collection_count; i++) {
        collection_destroy(db->collections[i]);
    }
    free(db->collections);
    if (db->pool != NULL) {
        buffer_pool_destroy(db->pool); /* flushes dirty pages */
    }
    page_manager_destroy(db->pm);
    free(db);
}

Collection *db_get_collection(Database *db, const char *name) {
    if (db == NULL || name == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < db->collection_count; i++) {
        if (strcmp(db->collections[i]->name, name) == 0) {
            return db->collections[i];
        }
    }
    return NULL;
}

size_t db_collection_count(const Database *db) {
    return db == NULL ? 0 : db->collection_count;
}

Collection *db_collection_at(const Database *db, size_t index) {
    if (db == NULL || index >= db->collection_count) {
        return NULL;
    }
    return db->collections[index];
}

int db_create_collection(Database *db, const char *name, Collection **out) {
    if (db == NULL || !valid_name(name)) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    if (db_get_collection(db, name) != NULL) {
        return NOSQLITE_ERR_ALREADY_EXISTS;
    }
    if (db->next_collection_id == 0) { /* wrapped around */
        return NOSQLITE_ERR_NO_SPACE;
    }

    int rc = NOSQLITE_OK;
    uint16_t id = db->next_collection_id;

    uint32_t first;
    Page *page = allocate(db->pool, &first, &rc);
    if (page == NULL) {
        return rc;
    }
    sp_init(page, PAGE_TYPE_DATA, id);
    buffer_pool_unpin(db->pool, first, 1);

    uint8_t record[6 + NOSQLITE_MAX_COLLECTION_NAME + 1];
    size_t name_len = strlen(name);
    put_u16(record, id);
    put_u32(record + 2, first);
    memcpy(record + 6, name, name_len + 1);

    Page *catalog = fetch(db->pool, db->catalog_page, &rc);
    if (catalog == NULL) {
        page_allocator_free_page(db->pool, first);
        return rc;
    }
    uint16_t slot;
    rc = sp_insert(catalog, record, (uint16_t)(7 + name_len), &slot);
    buffer_pool_unpin(db->pool, db->catalog_page, rc == NOSQLITE_OK);
    if (rc != NOSQLITE_OK) {
        page_allocator_free_page(db->pool, first);
        return rc; /* NO_SPACE: catalog page is full */
    }

    Collection *c = collection_new(db, name, id, first);
    if (c == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    rc = db_add_collection(db, c);
    if (rc != NOSQLITE_OK) {
        collection_destroy(c);
        return rc;
    }
    db->next_collection_id++;
    if (out != NULL) {
        *out = c;
    }
    return NOSQLITE_OK;
}

/* ---- collection ------------------------------------------------------- */

const char *collection_name(const Collection *c) {
    return c == NULL ? NULL : c->name;
}

size_t collection_count(const Collection *c) {
    return c == NULL ? 0 : primary_index_count(c->index);
}

/* Tries to place a record in an existing page. */
static int insert_into_page(Collection *c, uint32_t page_id, const uint8_t *doc, uint16_t len,
                            uint16_t *out_slot) {
    int rc;
    Page *page = fetch(c->db->pool, page_id, &rc);
    if (page == NULL) {
        return rc;
    }
    rc = sp_insert(page, doc, len, out_slot);
    buffer_pool_unpin(c->db->pool, page_id, rc == NOSQLITE_OK);
    return rc;
}

/* Allocates a new page, links it after the tail and stores the record in it. */
static int insert_into_new_page(Collection *c, const uint8_t *doc, uint16_t len,
                                uint32_t *out_page, uint16_t *out_slot) {
    BufferPool *pool = c->db->pool;
    int rc = NOSQLITE_OK;
    uint32_t new_id;
    Page *page = allocate(pool, &new_id, &rc);
    if (page == NULL) {
        return rc;
    }
    sp_init(page, PAGE_TYPE_DATA, c->id);
    rc = sp_insert(page, doc, len, out_slot);
    buffer_pool_unpin(pool, new_id, 1);
    if (rc != NOSQLITE_OK) {
        page_allocator_free_page(pool, new_id);
        return rc;
    }

    Page *tail = fetch(pool, c->tail_page, &rc);
    if (tail == NULL) {
        page_allocator_free_page(pool, new_id);
        return rc;
    }
    page_get_header(tail)->next_page_id = new_id;
    buffer_pool_unpin(pool, c->tail_page, 1);

    c->tail_page = new_id;
    *out_page = new_id;
    return NOSQLITE_OK;
}

int collection_insert(Collection *c, const uint8_t *doc, size_t len, Uuid *out_id) {
    if (c == NULL || doc == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }

    uint8_t *full = NULL;
    size_t full_len = 0;
    Uuid id;
    int rc = doc_ensure_id(doc, len, &full, &full_len, &id);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    if (full_len > NOSQLITE_MAX_DOC_SIZE) {
        free(full);
        return NOSQLITE_ERR_DOC_TOO_LARGE;
    }
    if (primary_index_get(c->index, &id, NULL) == NOSQLITE_OK) {
        free(full);
        return NOSQLITE_ERR_ALREADY_EXISTS;
    }

    uint32_t page_id = c->hint_page;
    uint16_t slot = 0;
    rc = insert_into_page(c, page_id, full, (uint16_t)full_len, &slot);
    if (rc == NOSQLITE_ERR_NO_SPACE && c->tail_page != c->hint_page) {
        page_id = c->tail_page;
        rc = insert_into_page(c, page_id, full, (uint16_t)full_len, &slot);
    }
    if (rc == NOSQLITE_ERR_NO_SPACE) {
        rc = insert_into_new_page(c, full, (uint16_t)full_len, &page_id, &slot);
    }
    free(full);
    if (rc != NOSQLITE_OK) {
        return rc;
    }

    c->hint_page = page_id;
    RecordLocation loc = {.page_id = page_id, .slot = slot};
    rc = primary_index_put(c->index, &id, loc);
    if (rc != NOSQLITE_OK) {
        /* Roll back the stored record so storage and index stay consistent. */
        int e;
        Page *page = fetch(c->db->pool, page_id, &e);
        if (page != NULL) {
            sp_delete(page, slot);
            buffer_pool_unpin(c->db->pool, page_id, 1);
        }
        return rc;
    }
    if (out_id != NULL) {
        *out_id = id;
    }
    return NOSQLITE_OK;
}

int collection_find_by_id(Collection *c, const Uuid *id, uint8_t **out_doc, size_t *out_len) {
    if (c == NULL || id == NULL || out_doc == NULL || out_len == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    RecordLocation loc;
    int rc = primary_index_get(c->index, id, &loc);
    if (rc != NOSQLITE_OK) {
        return rc;
    }

    Page *page = fetch(c->db->pool, loc.page_id, &rc);
    if (page == NULL) {
        return rc;
    }
    const uint8_t *data;
    uint16_t len;
    rc = sp_get(page, loc.slot, &data, &len);
    if (rc == NOSQLITE_OK) {
        uint8_t *copy = malloc(len ? len : 1);
        if (copy == NULL) {
            rc = NOSQLITE_ERR_OUT_OF_MEMORY;
        } else {
            memcpy(copy, data, len);
            *out_doc = copy;
            *out_len = len;
        }
    }
    buffer_pool_unpin(c->db->pool, loc.page_id, 0);
    return rc;
}

/* Removes an empty, non-first page from the chain and frees it. */
static int unlink_page(Collection *c, uint32_t page_id, uint32_t next_id) {
    BufferPool *pool = c->db->pool;
    int rc = NOSQLITE_OK;

    uint32_t prev_id = c->first_page;
    uint32_t guard = 0;
    while (1) {
        Page *prev = fetch(pool, prev_id, &rc);
        if (prev == NULL) {
            return rc;
        }
        PageHeader *ph = page_get_header(prev);
        if (ph->next_page_id == page_id) {
            ph->next_page_id = next_id;
            buffer_pool_unpin(pool, prev_id, 1);
            break;
        }
        uint32_t next = ph->next_page_id;
        buffer_pool_unpin(pool, prev_id, 0);
        if (next == 0 || ++guard > 0xFFFFFF) {
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }
        prev_id = next;
    }

    if (c->tail_page == page_id) {
        c->tail_page = prev_id;
    }
    if (c->hint_page == page_id) {
        c->hint_page = c->first_page;
    }
    return page_allocator_free_page(pool, page_id);
}

int collection_delete(Collection *c, const Uuid *id) {
    if (c == NULL || id == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    RecordLocation loc;
    int rc = primary_index_get(c->index, id, &loc);
    if (rc != NOSQLITE_OK) {
        return rc;
    }

    Page *page = fetch(c->db->pool, loc.page_id, &rc);
    if (page == NULL) {
        return rc;
    }
    rc = sp_delete(page, loc.slot);
    uint16_t live = sp_live_count(page);
    uint32_t next = page_get_header_const(page)->next_page_id;
    buffer_pool_unpin(c->db->pool, loc.page_id, rc == NOSQLITE_OK);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    primary_index_remove(c->index, id);

    if (live == 0 && loc.page_id != c->first_page) {
        return unlink_page(c, loc.page_id, next);
    }
    c->hint_page = loc.page_id;
    return NOSQLITE_OK;
}

int collection_scan(Collection *c, DocVisitor visitor, void *ctx) {
    if (c == NULL || visitor == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    BufferPool *pool = c->db->pool;
    uint32_t page_id = c->first_page;
    int rc = NOSQLITE_OK;

    while (page_id != 0) {
        Page *page = fetch(pool, page_id, &rc);
        if (page == NULL) {
            return rc;
        }
        const PageHeader *h = page_get_header_const(page);
        uint16_t slots = h->slot_count;
        uint32_t next = h->next_page_id;
        for (uint16_t slot = 0; slot < slots; slot++) {
            const uint8_t *data;
            uint16_t len;
            if (sp_get(page, slot, &data, &len) != NOSQLITE_OK) {
                continue;
            }
            if (visitor(data, len, ctx) != 0) {
                buffer_pool_unpin(pool, page_id, 0);
                return NOSQLITE_OK;
            }
        }
        buffer_pool_unpin(pool, page_id, 0);
        page_id = next;
    }
    return NOSQLITE_OK;
}
