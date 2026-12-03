#include "database.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../bson/json.h"
#include "../bson/uuid.h"
#include "../core/index/primary_index.h"
#include "../core/index/secondary_index.h"
#include "../core/memory/buffer_pool/buffer_pool.h"
#include "../core/storage/page_allocator.h"
#include "../core/storage/page_manager.h"
#include "../core/util/buf.h"
#include "../errors/storage_error.h"
#include "../platform/platform.h"

#define POOL_FRAMES 512

struct Collection {
    Database *db;
    char *name;
    uint16_t id;
    uint8_t uuid[16];
    Heap heap;
    RecordLocation catalog_loc;
    PrimaryIndex *pk;
    uint64_t data_size;
    SecondaryIndex **idx;
    size_t nidx;
};

struct Database {
    char *path;
    char *name;
    PageManager *pm;
    BufferPool *pool;
    Heap catalog;
    Collection **colls;
    size_t ncolls;
    size_t cap;
};

/* ---- small helpers ---------------------------------------------------------- */

static char *dup_str(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p != NULL) {
        memcpy(p, s, n);
    }
    return p;
}

static bool id_key(const BsonValue *id, Buf *key) {
    buf_clear(key);
    return bson_key_append(key, id);
}

static void collection_destroy(Collection *c) {
    if (c != NULL) {
        primary_index_destroy(c->pk);
        for (size_t i = 0; i < c->nidx; i++) {
            sindex_destroy(c->idx[i]);
        }
        free(c->idx);
        free(c->name);
        free(c);
    }
}

static int add_index(Collection *c, SecondaryIndex *si) {
    SecondaryIndex **grown = realloc(c->idx, (c->nidx + 1) * sizeof(SecondaryIndex *));
    if (grown == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    c->idx = grown;
    c->idx[c->nidx++] = si;
    return NOSQLITE_OK;
}

static Collection *collection_new(Database *db, const char *name, uint16_t id) {
    Collection *c = calloc(1, sizeof(Collection));
    if (c == NULL) {
        return NULL;
    }
    c->name = dup_str(name);
    c->pk = primary_index_create();
    if (c->name == NULL || c->pk == NULL) {
        collection_destroy(c);
        return NULL;
    }
    c->db = db;
    c->id = id;
    return c;
}

static int db_add(Database *db, Collection *c) {
    if (db->ncolls == db->cap) {
        size_t cap = db->cap ? db->cap * 2 : 8;
        Collection **grown = realloc(db->colls, cap * sizeof(Collection *));
        if (grown == NULL) {
            return NOSQLITE_ERR_OUT_OF_MEMORY;
        }
        db->colls = grown;
        db->cap = cap;
    }
    db->colls[db->ncolls++] = c;
    return NOSQLITE_OK;
}

/* Catalog record:
 *   {name, id: int32, uuid: binary(4), first: int64,
 *    indexes: [{name, key: {field: 1|-1}, unique: bool, sparse: bool}]} */
static int catalog_record(const Collection *c, BsonDoc *out) {
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_string(&b, "name", c->name);
    bson_append_int32(&b, "id", c->id);
    bson_append_binary(&b, "uuid", BSON_SUBTYPE_UUID, c->uuid, 16);
    bson_append_int64(&b, "first", c->heap.first_page);
    bson_begin_array(&b, "indexes");
    for (size_t i = 0; i < c->nidx; i++) {
        const IndexSpec *s = sindex_spec(c->idx[i]);
        bson_begin_document(&b, NULL);
        bson_append_string(&b, "name", s->name);
        bson_append_document(&b, "key", s->key.data, s->key.len);
        bson_append_bool(&b, "unique", s->unique);
        bson_append_bool(&b, "sparse", s->sparse);
        bson_end(&b);
    }
    bson_end(&b);
    int rc = bson_builder_finish(&b, out);
    bson_builder_free(&b);
    return rc;
}

static int catalog_rewrite(Collection *c) {
    BsonDoc rec = {0};
    int rc = catalog_record(c, &rec);
    if (rc == NOSQLITE_OK) {
        rc = heap_update(&c->db->catalog, &c->catalog_loc, rec.data, rec.len);
    }
    bson_doc_free(&rec);
    return rc;
}

static int parse_index_specs(Collection *c, const BsonValue *indexes) {
    if (indexes->type != BSON_TYPE_ARRAY) {
        return NOSQLITE_ERR_FILE_CORRUPTED;
    }
    BsonIter it;
    bson_iter_init_value(&it, indexes);
    while (bson_iter_next(&it)) {
        BsonValue name, key, unique, sparse;
        if (it.value.type != BSON_TYPE_DOCUMENT ||
            !bson_find(it.value.v.doc.data, it.value.v.doc.len, "name", &name) || name.type != BSON_TYPE_STRING ||
            !bson_find(it.value.v.doc.data, it.value.v.doc.len, "key", &key) || key.type != BSON_TYPE_DOCUMENT ||
            bson_is_empty(key.v.doc.data, key.v.doc.len)) {
            return NOSQLITE_ERR_FILE_CORRUPTED;
        }
        IndexSpec spec = {.name = (char *)name.v.str.data};
        spec.key.data = (uint8_t *)key.v.doc.data;
        spec.key.len = key.v.doc.len;
        spec.unique = bson_find(it.value.v.doc.data, it.value.v.doc.len, "unique", &unique) && bson_is_truthy(&unique);
        spec.sparse = bson_find(it.value.v.doc.data, it.value.v.doc.len, "sparse", &sparse) && bson_is_truthy(&sparse);
        SecondaryIndex *si = sindex_create(&spec);
        if (si == NULL) {
            return NOSQLITE_ERR_OUT_OF_MEMORY;
        }
        if (add_index(c, si) != NOSQLITE_OK) {
            sindex_destroy(si);
            return NOSQLITE_ERR_OUT_OF_MEMORY;
        }
    }
    return NOSQLITE_OK;
}

/* Keys of a document for every secondary index (an array of c->nidx sets). */
static int index_keys(Collection *c, const uint8_t *doc, size_t len, KeySet **out, NsError *err) {
    *out = NULL;
    if (c->nidx == 0) {
        return NOSQLITE_OK;
    }
    KeySet *sets = calloc(c->nidx, sizeof(KeySet));
    if (sets == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    for (size_t i = 0; i < c->nidx; i++) {
        int rc = sindex_doc_keys(c->idx[i], doc, len, &sets[i], err);
        if (rc != NOSQLITE_OK) {
            for (size_t j = 0; j < i; j++) {
                keyset_free(&sets[j]);
            }
            free(sets);
            return rc;
        }
    }
    *out = sets;
    return NOSQLITE_OK;
}

static void free_index_keys(Collection *c, KeySet *sets) {
    if (sets != NULL) {
        for (size_t i = 0; i < c->nidx; i++) {
            keyset_free(&sets[i]);
        }
        free(sets);
    }
}

static int insert_index_keys(Collection *c, KeySet *sets, RecordLocation loc) {
    for (size_t i = 0; sets != NULL && i < c->nidx; i++) {
        int rc = sindex_insert(c->idx[i], &sets[i], loc);
        if (rc != NOSQLITE_OK) {
            for (size_t j = 0; j < i; j++) {
                sindex_remove(c->idx[j], &sets[j], loc);
            }
            return rc;
        }
    }
    return NOSQLITE_OK;
}

static void remove_index_keys(Collection *c, KeySet *sets, RecordLocation loc) {
    for (size_t i = 0; sets != NULL && i < c->nidx; i++) {
        sindex_remove(c->idx[i], &sets[i], loc);
    }
}

static int duplicate_key(Collection *c, const char *index_name, const uint8_t *pattern, size_t pattern_len,
                         const uint8_t *value, size_t value_len, NsError *err);

/* Unique constraint check; `self` is the document being replaced, if any. */
static int check_unique(Collection *c, KeySet *sets, RecordLocation self, bool has_self, NsError *err) {
    for (size_t i = 0; sets != NULL && i < c->nidx; i++) {
        const IndexSpec *s = sindex_spec(c->idx[i]);
        if (!s->unique) {
            continue;
        }
        const BsonDoc *dup = sindex_find_duplicate(c->idx[i], &sets[i], self, has_self);
        if (dup == NULL) {
            continue;
        }
        /* keyValue: {field: value, ...} from the key's positional values. */
        BsonBuilder b;
        bson_builder_init(&b);
        BsonIter kv, pat;
        bson_iter_init(&kv, dup->data, dup->len);
        bson_iter_init(&pat, s->key.data, s->key.len);
        while (bson_iter_next(&kv) && bson_iter_next(&pat)) {
            bson_append_value_n(&b, pat.key, pat.key_len, &kv.value);
        }
        BsonDoc value = {0};
        int rc = bson_builder_finish(&b, &value);
        bson_builder_free(&b);
        if (rc != NOSQLITE_OK) {
            return ns_error(err, NOSQLITE_ERR_DUPLICATE_KEY, MONGO_DUPLICATE_KEY, "E11000 duplicate key error");
        }
        rc = duplicate_key(c, s->name, s->key.data, s->key.len, value.data, value.len, err);
        bson_doc_free(&value);
        return rc;
    }
    return NOSQLITE_OK;
}

/* ---- loading ---------------------------------------------------------------------- */

typedef struct CatalogLoad {
    Database *db;
    int rc;
} CatalogLoad;

static int catalog_visitor(RecordLocation loc, const uint8_t *data, size_t len, void *ctx) {
    CatalogLoad *cl = ctx;
    BsonValue name, id, uuid, first;
    if (bson_validate(data, len, 0) != NOSQLITE_OK || !bson_find(data, len, "name", &name) ||
        name.type != BSON_TYPE_STRING || memchr(name.v.str.data, 0, name.v.str.len) != NULL ||
        !db_valid_collection_name(name.v.str.data) || !bson_find(data, len, "id", &id) ||
        id.type != BSON_TYPE_INT32 || id.v.i32 < 1 || id.v.i32 > UINT16_MAX || !bson_find(data, len, "uuid", &uuid) ||
        uuid.type != BSON_TYPE_BINARY || uuid.v.bin.len != 16 || !bson_find(data, len, "first", &first) ||
        first.type != BSON_TYPE_INT64 || first.v.i64 <= 0 || first.v.i64 > UINT32_MAX) {
        cl->rc = NOSQLITE_ERR_FILE_CORRUPTED;
        return 1;
    }
    Database *db = cl->db;
    for (size_t i = 0; i < db->ncolls; i++) {
        if (strcmp(db->colls[i]->name, name.v.str.data) == 0 || db->colls[i]->id == id.v.i32) {
            cl->rc = NOSQLITE_ERR_FILE_CORRUPTED;
            return 1;
        }
    }
    Collection *c = collection_new(db, name.v.str.data, (uint16_t)id.v.i32);
    if (c == NULL) {
        cl->rc = NOSQLITE_ERR_OUT_OF_MEMORY;
        return 1;
    }
    memcpy(c->uuid, uuid.v.bin.data, 16);
    c->catalog_loc = loc;
    c->heap.first_page = (uint32_t)first.v.i64;
    BsonValue indexes;
    if (bson_find(data, len, "indexes", &indexes)) {
        cl->rc = parse_index_specs(c, &indexes);
        if (cl->rc != NOSQLITE_OK) {
            collection_destroy(c);
            return 1;
        }
    }
    cl->rc = db_add(db, c);
    if (cl->rc != NOSQLITE_OK) {
        collection_destroy(c);
        return 1;
    }
    return 0;
}

typedef struct DocLoad {
    Collection *c;
    Buf key;
    int rc;
} DocLoad;

static int load_doc(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    DocLoad *dl = ctx;
    BsonValue id;
    if (bson_validate(doc, len, BSON_MAX_DOC_SIZE) != NOSQLITE_OK || !bson_find(doc, len, "_id", &id) ||
        !id_key(&id, &dl->key)) {
        dl->rc = NOSQLITE_ERR_FILE_CORRUPTED;
        return 1;
    }
    if (primary_index_get(dl->c->pk, dl->key.data, dl->key.len, NULL) == NOSQLITE_OK) {
        dl->rc = NOSQLITE_ERR_FILE_CORRUPTED; /* two documents with the same _id */
        return 1;
    }
    dl->rc = primary_index_put(dl->c->pk, dl->key.data, dl->key.len, loc);
    if (dl->rc != NOSQLITE_OK) {
        return 1;
    }
    if (dl->c->nidx > 0) {
        KeySet *sets = NULL;
        dl->rc = index_keys(dl->c, doc, len, &sets, NULL);
        if (dl->rc == NOSQLITE_OK) {
            dl->rc = insert_index_keys(dl->c, sets, loc);
        }
        free_index_keys(dl->c, sets);
        if (dl->rc != NOSQLITE_OK) {
            return 1;
        }
    }
    dl->c->data_size += len;
    return 0;
}

static int collection_load(Collection *c) {
    DocLoad dl = {.c = c, .rc = NOSQLITE_OK};
    buf_init(&dl.key);
    int rc = heap_attach(c->db->pool, PAGE_TYPE_DATA, c->id, c->heap.first_page, load_doc, &dl, &c->heap);
    buf_free(&dl.key);
    return rc != NOSQLITE_OK ? rc : dl.rc;
}

/* ---- database ----------------------------------------------------------------- */

static char *name_from_path(const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    char *name = dup_str(base);
    if (name != NULL) {
        char *dot = strrchr(name, '.');
        if (dot != NULL && dot != name) {
            *dot = '\0';
        }
    }
    return name;
}

int db_open(const char *path, Database **out) {
    if (path == NULL || out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    char *name = name_from_path(path);
    if (name == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    int rc = db_open_named(path, name, out);
    free(name);
    return rc;
}

int db_open_named(const char *path, const char *name, Database **out) {
    if (path == NULL || name == NULL || out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    Database *db = calloc(1, sizeof(Database));
    if (db == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    int rc = NOSQLITE_OK;
    db->path = dup_str(path);
    db->name = dup_str(name);
    if (db->path == NULL || db->name == NULL) {
        rc = NOSQLITE_ERR_OUT_OF_MEMORY;
        goto fail;
    }
    rc = page_manager_open(path, &db->pm);
    if (rc != NOSQLITE_OK) {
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

    uint32_t catalog_page = 0;
    rc = page_allocator_get_catalog_page(db->pool, &catalog_page);
    if (rc != NOSQLITE_OK) {
        goto fail;
    }
    if (catalog_page == 0) {
        rc = heap_create(db->pool, PAGE_TYPE_CATALOG, 0, &db->catalog);
        if (rc == NOSQLITE_OK) {
            rc = page_allocator_set_catalog_page(db->pool, db->catalog.first_page);
        }
    } else {
        CatalogLoad cl = {.db = db, .rc = NOSQLITE_OK};
        rc = heap_attach(db->pool, PAGE_TYPE_CATALOG, 0, catalog_page, catalog_visitor, &cl, &db->catalog);
        if (rc == NOSQLITE_OK) {
            rc = cl.rc;
        }
    }
    if (rc != NOSQLITE_OK) {
        goto fail;
    }
    for (size_t i = 0; i < db->ncolls; i++) {
        rc = collection_load(db->colls[i]);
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
    for (size_t i = 0; i < db->ncolls; i++) {
        collection_destroy(db->colls[i]);
    }
    free(db->colls);
    if (db->pool != NULL) {
        buffer_pool_destroy(db->pool); /* flushes dirty pages */
    }
    page_manager_destroy(db->pm);
    free(db->path);
    free(db->name);
    free(db);
}

int db_flush(Database *db) {
    if (db == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    return buffer_pool_flush_all_pages(db->pool);
}

int db_sync(Database *db) {
    int rc = db_flush(db);
    return rc != NOSQLITE_OK ? rc : page_manager_sync(db->pm);
}

const char *db_name(const Database *db) {
    return db == NULL ? NULL : db->name;
}

const char *db_path(const Database *db) {
    return db == NULL ? NULL : db->path;
}

uint64_t db_size_bytes(Database *db) {
    uint32_t pages = 0;
    if (db == NULL || page_allocator_page_count(db->pool, &pages) != NOSQLITE_OK) {
        return 0;
    }
    return (uint64_t)pages * NOSQLITE_PAGE_SIZE;
}

bool db_valid_collection_name(const char *name) {
    if (name == NULL) {
        return false;
    }
    size_t n = strlen(name);
    if (n == 0 || n > NOSQLITE_MAX_COLLECTION_NAME || name[0] == '.') {
        return false;
    }
    if (strncmp(name, "system.", 7) == 0 || strchr(name, '$') != NULL) {
        return false;
    }
    return true;
}

Collection *db_get_collection(Database *db, const char *name) {
    if (db == NULL || name == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < db->ncolls; i++) {
        if (strcmp(db->colls[i]->name, name) == 0) {
            return db->colls[i];
        }
    }
    return NULL;
}

size_t db_collection_count(const Database *db) {
    return db == NULL ? 0 : db->ncolls;
}

Collection *db_collection_at(const Database *db, size_t index) {
    if (db == NULL || index >= db->ncolls) {
        return NULL;
    }
    return db->colls[index];
}

/* Smallest unused id above the current maximum, wrapping to the first free
 * one when 65535 is taken. 0 when every id is in use. */
static uint16_t choose_id(const Database *db) {
    uint32_t max = 0;
    for (size_t i = 0; i < db->ncolls; i++) {
        if (db->colls[i]->id > max) {
            max = db->colls[i]->id;
        }
    }
    if (max < UINT16_MAX) {
        return (uint16_t)(max + 1);
    }
    uint8_t *used = calloc(65536 / 8, 1);
    if (used == NULL) {
        return 0;
    }
    for (size_t i = 0; i < db->ncolls; i++) {
        used[db->colls[i]->id / 8] |= (uint8_t)(1u << (db->colls[i]->id % 8));
    }
    uint16_t found = 0;
    for (uint32_t id = 1; id <= UINT16_MAX; id++) {
        if (!(used[id / 8] & (1u << (id % 8)))) {
            found = (uint16_t)id;
            break;
        }
    }
    free(used);
    return found;
}

int db_create_collection(Database *db, const char *name, Collection **out, NsError *err) {
    if (db == NULL || name == NULL) {
        return ns_error(err, NOSQLITE_ERR_INVALID_ARGUMENT, MONGO_INVALID_NAMESPACE, "missing collection name");
    }
    if (!db_valid_collection_name(name)) {
        return ns_error(err, NOSQLITE_ERR_INVALID_ARGUMENT, MONGO_INVALID_NAMESPACE,
                        "Invalid collection name: '%s'", name);
    }
    if (db_get_collection(db, name) != NULL) {
        return ns_error(err, NOSQLITE_ERR_ALREADY_EXISTS, MONGO_NAMESPACE_EXISTS,
                        "Collection %s.%s already exists.", db->name, name);
    }
    uint16_t id = choose_id(db);
    if (id == 0) {
        return ns_error(err, NOSQLITE_ERR_NO_SPACE, MONGO_OPERATION_FAILED, "too many collections");
    }
    Collection *c = collection_new(db, name, id);
    if (c == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    Uuid u;
    uuid_generate(&u);
    memcpy(c->uuid, u.bytes, 16);

    int rc = heap_create(db->pool, PAGE_TYPE_DATA, id, &c->heap);
    if (rc != NOSQLITE_OK) {
        collection_destroy(c);
        return ns_error_from_rc(err, rc);
    }
    BsonDoc rec = {0};
    rc = catalog_record(c, &rec);
    if (rc == NOSQLITE_OK) {
        rc = heap_insert(&db->catalog, rec.data, rec.len, &c->catalog_loc);
    }
    bson_doc_free(&rec);
    if (rc == NOSQLITE_OK) {
        rc = db_add(db, c);
        if (rc != NOSQLITE_OK) {
            heap_delete(&db->catalog, c->catalog_loc);
        }
    }
    if (rc != NOSQLITE_OK) {
        heap_drop(&c->heap);
        collection_destroy(c);
        return ns_error_from_rc(err, rc);
    }
    if (out != NULL) {
        *out = c;
    }
    return NOSQLITE_OK;
}

int db_drop_collection(Database *db, const char *name, NsError *err) {
    if (db == NULL || name == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    size_t i = 0;
    while (i < db->ncolls && strcmp(db->colls[i]->name, name) != 0) {
        i++;
    }
    if (i == db->ncolls) {
        return ns_error(err, NOSQLITE_ERR_NOT_FOUND, MONGO_NAMESPACE_NOT_FOUND, "ns not found");
    }
    Collection *c = db->colls[i];
    /* Catalog first: if freeing the pages fails half way the space leaks,
     * but the file never points at freed pages. */
    int rc = heap_delete(&db->catalog, c->catalog_loc);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(err, rc);
    }
    memmove(db->colls + i, db->colls + i + 1, (db->ncolls - i - 1) * sizeof(Collection *));
    db->ncolls--;
    rc = heap_drop(&c->heap);
    collection_destroy(c);
    return rc == NOSQLITE_OK ? NOSQLITE_OK : ns_error_from_rc(err, rc);
}

int db_stats(Database *db, DbStats *out) {
    if (db == NULL || out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    memset(out, 0, sizeof(*out));
    for (size_t i = 0; i < db->ncolls; i++) {
        Collection *c = db->colls[i];
        out->collections++;
        out->objects += collection_count(c);
        out->data_size += c->data_size;
        out->storage_size += heap_storage_bytes(&c->heap);
        out->indexes += 1 + c->nidx;
        out->index_size += (uint64_t)collection_count(c) * 48u;
        for (size_t j = 0; j < c->nidx; j++) {
            out->index_size += (uint64_t)sindex_entry_count(c->idx[j]) * 64u;
        }
    }
    out->file_size = db_size_bytes(db);
    return NOSQLITE_OK;
}

/* ---- collections ------------------------------------------------------------- */

const char *collection_name(const Collection *c) {
    return c == NULL ? NULL : c->name;
}

Database *collection_db(const Collection *c) {
    return c == NULL ? NULL : c->db;
}

size_t collection_count(const Collection *c) {
    return c == NULL ? 0 : primary_index_count(c->pk);
}

uint64_t collection_data_size(const Collection *c) {
    return c == NULL ? 0 : c->data_size;
}

uint64_t collection_storage_size(const Collection *c) {
    return c == NULL ? 0 : heap_storage_bytes(&c->heap);
}

const uint8_t *collection_uuid(const Collection *c) {
    return c == NULL ? NULL : c->uuid;
}

/* "{ _id: 1 }" as in MongoDB's duplicate key messages. */
static void format_key_value(Buf *out, const uint8_t *doc, size_t len) {
    BsonIter it;
    buf_puts(out, "{ ");
    bool first = true;
    if (bson_iter_init(&it, doc, len)) {
        while (bson_iter_next(&it)) {
            if (!first) {
                buf_puts(out, ", ");
            }
            first = false;
            buf_append(out, it.key, it.key_len);
            buf_puts(out, ": ");
            bson_value_to_json(out, &it.value, JSON_SPACED);
        }
    }
    buf_puts(out, " }");
}

static int duplicate_key(Collection *c, const char *index_name, const uint8_t *pattern, size_t pattern_len,
                         const uint8_t *value, size_t value_len, NsError *err) {
    if (err == NULL) {
        return NOSQLITE_ERR_DUPLICATE_KEY;
    }
    Buf text;
    buf_init(&text);
    format_key_value(&text, value, value_len);
    ns_error(err, NOSQLITE_ERR_DUPLICATE_KEY, MONGO_DUPLICATE_KEY,
             "E11000 duplicate key error collection: %s.%s index: %s dup key: %s", c->db->name, c->name,
             index_name, text.oom ? "{ ? }" : buf_cstr(&text));
    buf_free(&text);

    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_document(&b, "keyPattern", pattern, pattern_len);
    bson_append_document(&b, "keyValue", value, value_len);
    BsonDoc details = {0};
    if (bson_builder_finish(&b, &details) == NOSQLITE_OK && details.len <= sizeof(err->details)) {
        memcpy(err->details, details.data, details.len);
        err->details_len = details.len;
    }
    bson_doc_free(&details);
    bson_builder_free(&b);
    return NOSQLITE_ERR_DUPLICATE_KEY;
}

static int duplicate_id(Collection *c, const BsonValue *id, NsError *err) {
    static const uint8_t pattern[] = {14, 0, 0, 0, 0x10, '_', 'i', 'd', 0, 1, 0, 0, 0, 0}; /* {_id: 1} */
    BsonBuilder b;
    bson_builder_init(&b);
    bson_append_value(&b, "_id", id);
    BsonDoc value = {0};
    int rc = bson_builder_finish(&b, &value);
    bson_builder_free(&b);
    if (rc != NOSQLITE_OK) {
        return ns_error(err, NOSQLITE_ERR_DUPLICATE_KEY, MONGO_DUPLICATE_KEY, "E11000 duplicate key error");
    }
    rc = duplicate_key(c, "_id_", pattern, sizeof(pattern), value.data, value.len, err);
    bson_doc_free(&value);
    return rc;
}

static int check_id_type(const BsonValue *id, NsError *err) {
    if (id->type == BSON_TYPE_ARRAY || id->type == BSON_TYPE_REGEX || id->type == BSON_TYPE_UNDEFINED) {
        return ns_error(err, NOSQLITE_ERR_DOC_INVALID, MONGO_INVALID_ID_FIELD,
                        "The '_id' value cannot be of type %s", bson_type_name(id->type));
    }
    return NOSQLITE_OK;
}

static int validate_doc(const uint8_t *doc, size_t len, NsError *err) {
    if (doc == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    int rc = bson_validate(doc, len, BSON_MAX_DOC_SIZE);
    if (rc == NOSQLITE_ERR_DOC_TOO_LARGE) {
        return ns_error(err, rc, MONGO_BSON_OBJECT_TOO_LARGE,
                        "object to insert too large. size in bytes: %zu, max size: %d", len, BSON_MAX_DOC_SIZE);
    }
    if (rc != NOSQLITE_OK) {
        return ns_error(err, rc, MONGO_BAD_VALUE, "invalid BSON document");
    }
    return NOSQLITE_OK;
}

/* Copy of the document with _id as the first field (MongoDB moves it there).
 * A new ObjectId is used when id is NULL. */
static int with_id_first(const uint8_t *doc, size_t len, const BsonValue *id, BsonDoc *out) {
    BsonBuilder b;
    bson_builder_init_max(&b, BSON_MAX_DOC_SIZE);
    BsonValue generated;
    if (id == NULL) {
        generated.type = BSON_TYPE_OID;
        bson_oid_generate(generated.v.oid);
        id = &generated;
    }
    bson_append_value(&b, "_id", id);
    BsonIter it;
    bson_iter_init(&it, doc, len);
    while (bson_iter_next(&it)) {
        if (!(it.key_len == 3 && memcmp(it.key, "_id", 3) == 0)) {
            bson_append_iter(&b, &it);
        }
    }
    int rc = bson_builder_finish(&b, out);
    bson_builder_free(&b);
    return rc;
}

int collection_insert(Collection *c, const uint8_t *doc, size_t len, BsonDoc *out_id, NsError *err) {
    if (c == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    int rc = validate_doc(doc, len, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    BsonDoc owned = {0};
    const uint8_t *final_doc = doc;
    size_t final_len = len;
    BsonValue id;
    bool has_id = bson_find(doc, len, "_id", &id);
    if (has_id) {
        rc = check_id_type(&id, err);
        if (rc != NOSQLITE_OK) {
            return rc;
        }
    }
    const char *first = bson_first_key(doc, len);
    if (!has_id || first == NULL || strcmp(first, "_id") != 0) {
        rc = with_id_first(doc, len, has_id ? &id : NULL, &owned);
        if (rc != NOSQLITE_OK) {
            return ns_error(err, rc, MONGO_BSON_OBJECT_TOO_LARGE, "document too large after adding _id");
        }
        final_doc = owned.data;
        final_len = owned.len;
        bson_find(final_doc, final_len, "_id", &id);
    }

    Buf key;
    buf_init(&key);
    if (!id_key(&id, &key)) {
        rc = ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
        goto done;
    }
    if (primary_index_get(c->pk, key.data, key.len, NULL) == NOSQLITE_OK) {
        rc = duplicate_id(c, &id, err);
        goto done;
    }
    KeySet *sets = NULL;
    rc = index_keys(c, final_doc, final_len, &sets, err);
    if (rc == NOSQLITE_OK) {
        RecordLocation none = {0, 0};
        rc = check_unique(c, sets, none, false, err);
    }
    if (rc != NOSQLITE_OK) {
        free_index_keys(c, sets);
        goto done;
    }
    RecordLocation loc;
    rc = heap_insert(&c->heap, final_doc, final_len, &loc);
    if (rc != NOSQLITE_OK) {
        free_index_keys(c, sets);
        ns_error_from_rc(err, rc);
        goto done;
    }
    rc = primary_index_put(c->pk, key.data, key.len, loc);
    if (rc == NOSQLITE_OK) {
        rc = insert_index_keys(c, sets, loc);
        if (rc != NOSQLITE_OK) {
            primary_index_remove(c->pk, key.data, key.len);
        }
    }
    free_index_keys(c, sets);
    if (rc != NOSQLITE_OK) {
        heap_delete(&c->heap, loc); /* keep storage and indexes consistent */
        ns_error_from_rc(err, rc);
        goto done;
    }
    c->data_size += final_len;
    if (out_id != NULL) {
        BsonBuilder b;
        bson_builder_init(&b);
        bson_append_value(&b, "_id", &id);
        rc = bson_builder_finish(&b, out_id);
        bson_builder_free(&b);
    }
done:
    buf_free(&key);
    bson_doc_free(&owned);
    return rc;
}

int collection_locate_key(Collection *c, const uint8_t *key, size_t key_len, RecordLocation *out) {
    if (c == NULL || key == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    return primary_index_get(c->pk, key, key_len, out);
}

int collection_locate_id(Collection *c, const BsonValue *id, RecordLocation *out) {
    if (c == NULL || id == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    Buf key;
    buf_init(&key);
    int rc = id_key(id, &key) ? primary_index_get(c->pk, key.data, key.len, out) : NOSQLITE_ERR_OUT_OF_MEMORY;
    buf_free(&key);
    return rc;
}

int collection_read(Collection *c, RecordLocation loc, BsonDoc *out) {
    if (c == NULL || out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    return heap_read(&c->heap, loc, &out->data, &out->len);
}

int collection_find_by_id(Collection *c, const BsonValue *id, BsonDoc *out) {
    RecordLocation loc;
    int rc = collection_locate_id(c, id, &loc);
    return rc != NOSQLITE_OK ? rc : collection_read(c, loc, out);
}

int collection_remove(Collection *c, RecordLocation loc) {
    if (c == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    BsonDoc doc = {0};
    int rc = collection_read(c, loc, &doc);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    BsonValue id;
    Buf key;
    buf_init(&key);
    KeySet *sets = NULL;
    if (!bson_find(doc.data, doc.len, "_id", &id) || !id_key(&id, &key)) {
        rc = NOSQLITE_ERR_FILE_CORRUPTED;
    } else {
        rc = index_keys(c, doc.data, doc.len, &sets, NULL);
        if (rc == NOSQLITE_OK) {
            rc = heap_delete(&c->heap, loc);
        }
        if (rc == NOSQLITE_OK) {
            primary_index_remove(c->pk, key.data, key.len);
            remove_index_keys(c, sets, loc);
            c->data_size -= doc.len <= c->data_size ? doc.len : c->data_size;
        }
    }
    free_index_keys(c, sets);
    buf_free(&key);
    bson_doc_free(&doc);
    return rc;
}

int collection_delete_by_id(Collection *c, const BsonValue *id) {
    RecordLocation loc;
    int rc = collection_locate_id(c, id, &loc);
    return rc != NOSQLITE_OK ? rc : collection_remove(c, loc);
}

int collection_replace(Collection *c, RecordLocation *loc, const uint8_t *doc, size_t len, NsError *err) {
    if (c == NULL || loc == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    int rc = validate_doc(doc, len, err);
    if (rc != NOSQLITE_OK) {
        return rc;
    }
    BsonDoc old = {0};
    rc = collection_read(c, *loc, &old);
    if (rc != NOSQLITE_OK) {
        return ns_error_from_rc(err, rc);
    }
    BsonValue old_id, new_id;
    Buf old_key, new_key;
    buf_init(&old_key);
    buf_init(&new_key);
    if (!bson_find(old.data, old.len, "_id", &old_id) || !bson_find(doc, len, "_id", &new_id) ||
        !id_key(&old_id, &old_key) || !id_key(&new_id, &new_key) || old_key.len != new_key.len ||
        memcmp(old_key.data, new_key.data, old_key.len) != 0) {
        rc = ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_IMMUTABLE_FIELD,
                      "Performing an update on the path '_id' would modify the immutable field '_id'");
        goto done;
    }
    KeySet *old_sets = NULL, *new_sets = NULL;
    rc = index_keys(c, old.data, old.len, &old_sets, err);
    if (rc == NOSQLITE_OK) {
        rc = index_keys(c, doc, len, &new_sets, err);
    }
    if (rc == NOSQLITE_OK) {
        rc = check_unique(c, new_sets, *loc, true, err);
    }
    RecordLocation moved = *loc;
    if (rc == NOSQLITE_OK) {
        rc = heap_update(&c->heap, &moved, doc, len);
        if (rc != NOSQLITE_OK) {
            ns_error_from_rc(err, rc);
        }
    }
    if (rc == NOSQLITE_OK) {
        if (moved.page_id != loc->page_id || moved.slot != loc->slot) {
            primary_index_put(c->pk, new_key.data, new_key.len, moved);
        }
        remove_index_keys(c, old_sets, *loc);
        rc = insert_index_keys(c, new_sets, moved);
        if (rc != NOSQLITE_OK) {
            ns_error_from_rc(err, rc);
        }
        *loc = moved;
        c->data_size = c->data_size - old.len + len;
    }
    free_index_keys(c, old_sets);
    free_index_keys(c, new_sets);
done:
    buf_free(&old_key);
    buf_free(&new_key);
    bson_doc_free(&old);
    return rc;
}

/* ---- secondary indexes ------------------------------------------------------- */

size_t collection_index_count(const Collection *c) {
    return c == NULL ? 0 : c->nidx;
}

SecondaryIndex *collection_index_at(const Collection *c, size_t i) {
    return c == NULL || i >= c->nidx ? NULL : c->idx[i];
}

SecondaryIndex *collection_find_index(const Collection *c, const char *name) {
    for (size_t i = 0; c != NULL && i < c->nidx; i++) {
        if (strcmp(sindex_spec(c->idx[i])->name, name) == 0) {
            return c->idx[i];
        }
    }
    return NULL;
}

static bool is_id_pattern(const uint8_t *key, size_t len) {
    BsonValue v;
    return bson_count_keys(key, len) == 1 && bson_find(key, len, "_id", &v);
}

typedef struct BuildCtx {
    Collection *c;
    SecondaryIndex *si;
    NsError *err;
    int rc;
} BuildCtx;

static int build_visitor(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    BuildCtx *b = ctx;
    KeySet keys;
    b->rc = sindex_doc_keys(b->si, doc, len, &keys, b->err);
    if (b->rc != NOSQLITE_OK) {
        return 1;
    }
    const IndexSpec *s = sindex_spec(b->si);
    if (s->unique && sindex_find_duplicate(b->si, &keys, loc, true) != NULL) {
        /* Report it like an insert would, through a temporary collection view. */
        SecondaryIndex **saved = b->c->idx;
        size_t saved_n = b->c->nidx;
        b->c->idx = &b->si;
        b->c->nidx = 1;
        b->rc = check_unique(b->c, &keys, loc, true, b->err);
        b->c->idx = saved;
        b->c->nidx = saved_n;
        keyset_free(&keys);
        return 1;
    }
    b->rc = sindex_insert(b->si, &keys, loc);
    keyset_free(&keys);
    if (b->rc != NOSQLITE_OK) {
        ns_error_from_rc(b->err, b->rc);
        return 1;
    }
    return 0;
}

int collection_create_index(Collection *c, const IndexSpec *spec, bool *created, NsError *err) {
    if (created != NULL) {
        *created = false;
    }
    if (c == NULL || spec == NULL || spec->key.data == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    if (bson_validate(spec->key.data, spec->key.len, 0) != NOSQLITE_OK || bson_is_empty(spec->key.data, spec->key.len)) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_CANNOT_CREATE_INDEX, "Index keys cannot be an empty field.");
    }
    BsonIter it;
    bson_iter_init(&it, spec->key.data, spec->key.len);
    while (bson_iter_next(&it)) {
        if (it.value.type == BSON_TYPE_STRING) {
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_CANNOT_CREATE_INDEX,
                            "noSqlite does not support '%s' indexes (only ascending/descending keys)", it.value.v.str.data);
        }
        if (!bson_is_number(&it.value) || bson_as_double(&it.value) == 0.0) {
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_CANNOT_CREATE_INDEX,
                            "Values in the index key pattern can only be 1 or -1, found: %s for field %s",
                            bson_type_name(it.value.type), it.key);
        }
        if (it.key_len == 0 || it.key[0] == '$' || it.key[0] == '.' || it.key[it.key_len - 1] == '.' ||
            strstr(it.key, "..") != NULL) {
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_CANNOT_CREATE_INDEX, "Index key contains an illegal field name: '%s'",
                            it.key);
        }
    }
    if (spec->name == NULL || spec->name[0] == '\0') {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_CANNOT_CREATE_INDEX, "index name cannot be empty");
    }
    if (is_id_pattern(spec->key.data, spec->key.len)) {
        if (strcmp(spec->name, "_id_") != 0) {
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_INDEX_OPTIONS_CONFLICT,
                            "Index already exists with a different name: _id_");
        }
        return NOSQLITE_OK; /* the primary index always exists */
    }
    if (strcmp(spec->name, "_id_") == 0) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_INDEX_KEY_SPECS_CONFLICT,
                        "An existing index has the same name as the requested index: _id_");
    }
    for (size_t i = 0; i < c->nidx; i++) {
        const IndexSpec *s = sindex_spec(c->idx[i]);
        bool same_key = s->key.len == spec->key.len && memcmp(s->key.data, spec->key.data, s->key.len) == 0;
        bool same_name = strcmp(s->name, spec->name) == 0;
        bool same_options = s->unique == spec->unique && s->sparse == spec->sparse;
        if (same_name && same_key && same_options) {
            return NOSQLITE_OK; /* already exists */
        }
        if (same_name) {
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_INDEX_KEY_SPECS_CONFLICT,
                            "An existing index has the same name as the requested index but a different key or options: %s",
                            spec->name);
        }
        if (same_key) {
            return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_INDEX_OPTIONS_CONFLICT,
                            "Index already exists with a different name: %s", s->name);
        }
    }
    SecondaryIndex *si = sindex_create(spec);
    if (si == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    BuildCtx b = {.c = c, .si = si, .err = err, .rc = NOSQLITE_OK};
    int rc = heap_scan(&c->heap, build_visitor, &b);
    if (rc == NOSQLITE_OK) {
        rc = b.rc;
    } else {
        ns_error_from_rc(err, rc);
    }
    if (rc == NOSQLITE_OK) {
        rc = add_index(c, si);
        if (rc == NOSQLITE_OK) {
            rc = catalog_rewrite(c);
            if (rc != NOSQLITE_OK) {
                c->nidx--;
            }
        }
        if (rc != NOSQLITE_OK) {
            ns_error_from_rc(err, rc);
        }
    }
    if (rc != NOSQLITE_OK) {
        sindex_destroy(si);
        return rc;
    }
    if (created != NULL) {
        *created = true;
    }
    return NOSQLITE_OK;
}

int collection_drop_index(Collection *c, const char *name, NsError *err) {
    if (c == NULL || name == NULL) {
        return ns_error_from_rc(err, NOSQLITE_ERR_INVALID_ARGUMENT);
    }
    if (strcmp(name, "_id_") == 0) {
        return ns_error(err, NOSQLITE_ERR_BAD_QUERY, MONGO_INVALID_OPTIONS, "cannot drop _id index");
    }
    if (strcmp(name, "*") == 0) {
        for (size_t i = 0; i < c->nidx; i++) {
            sindex_destroy(c->idx[i]);
        }
        c->nidx = 0;
        int rc = catalog_rewrite(c);
        return rc == NOSQLITE_OK ? NOSQLITE_OK : ns_error_from_rc(err, rc);
    }
    for (size_t i = 0; i < c->nidx; i++) {
        if (strcmp(sindex_spec(c->idx[i])->name, name) == 0) {
            sindex_destroy(c->idx[i]);
            memmove(c->idx + i, c->idx + i + 1, (c->nidx - i - 1) * sizeof(SecondaryIndex *));
            c->nidx--;
            int rc = catalog_rewrite(c);
            return rc == NOSQLITE_OK ? NOSQLITE_OK : ns_error_from_rc(err, rc);
        }
    }
    return ns_error(err, NOSQLITE_ERR_NOT_FOUND, MONGO_INDEX_NOT_FOUND, "index not found with name [%s]", name);
}

typedef struct ScanAdapter {
    DocVisitor visitor;
    void *ctx;
} ScanAdapter;

static int scan_adapter(RecordLocation loc, const uint8_t *doc, size_t len, void *ctx) {
    (void)loc;
    ScanAdapter *a = ctx;
    return a->visitor(doc, len, a->ctx);
}

int collection_scan(Collection *c, DocVisitor visitor, void *ctx) {
    if (c == NULL || visitor == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    ScanAdapter a = {.visitor = visitor, .ctx = ctx};
    return heap_scan(&c->heap, scan_adapter, &a);
}

int collection_scan_records(Collection *c, RecordVisitor visitor, void *ctx) {
    if (c == NULL || visitor == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    return heap_scan(&c->heap, visitor, ctx);
}
