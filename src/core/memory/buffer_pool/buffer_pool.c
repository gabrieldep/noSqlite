#include "buffer_pool.h"

#include <stdlib.h>
#include <string.h>

#include "../../../errors/storage_error.h"
#include "../../storage/page.h"
#include "../../storage/page_manager.h"
#include "../frame_metadata/frame_metadata.h"
#include "../lru_node/lru_node.h"
#include "../page_table/page_table.h"

#define NOSQLITE_INVALID_PAGE_ID ((uint32_t)-1)

struct BufferPool {
    size_t pool_size;
    PageManager *page_manager;

    Page *page_pool;
    FrameMetadata *frame_metadata;

    HashNode **page_table_buckets;
    HashNode *page_table_nodes;

    LRUList lru_list;
    LRUNode *lru_nodes;
};

BufferPool *buffer_pool_create(size_t pool_size, PageManager *page_manager) {
    if (pool_size == 0 || page_manager == NULL) {
        return NULL;
    }

    BufferPool *pool = calloc(1, sizeof(BufferPool));
    if (pool == NULL) {
        return NULL;
    }

    pool->pool_size = pool_size;
    pool->page_manager = page_manager;

    // 1. Allocate page memory array
    pool->page_pool = calloc(pool_size, sizeof(Page));
    if (pool->page_pool == NULL) {
        goto cleanup_pool;
    }

    // 2. Allocate frame metadata array and initialize slots
    pool->frame_metadata = calloc(pool_size, sizeof(FrameMetadata));
    if (pool->frame_metadata == NULL) {
        goto cleanup_page_pool;
    }
    for (size_t i = 0; i < pool_size; i++) {
        pool->frame_metadata[i].page_id = NOSQLITE_INVALID_PAGE_ID;
        pool->frame_metadata[i].pin_count = 0;
        pool->frame_metadata[i].is_dirty = false;
    }

    // 3. Allocate Page Table buckets and node pool
    pool->page_table_buckets = calloc(pool_size, sizeof(HashNode *));
    if (pool->page_table_buckets == NULL) {
        goto cleanup_frame_metadata;
    }

    pool->page_table_nodes = calloc(pool_size, sizeof(HashNode));
    if (pool->page_table_nodes == NULL) {
        goto cleanup_table_buckets;
    }

    // 4. Allocate LRU node pool and initialize list
    pool->lru_nodes = calloc(pool_size, sizeof(LRUNode));
    if (pool->lru_nodes == NULL) {
        goto cleanup_table_nodes;
    }
    lru_init(&pool->lru_list, pool->lru_nodes, pool_size);

    return pool;

cleanup_table_nodes:
    free(pool->page_table_nodes);

cleanup_table_buckets:
    free(pool->page_table_buckets);

cleanup_frame_metadata:
    free(pool->frame_metadata);

cleanup_page_pool:
    free(pool->page_pool);

cleanup_pool:
    free(pool);
    return NULL;
}

void buffer_pool_destroy(BufferPool *pool) {
    if (pool == NULL) {
        return;
    }

    // Flush dirty pages to disk before destroying the pool
    buffer_pool_flush_all_pages(pool);

    free(pool->lru_nodes);
    free(pool->page_table_nodes);
    free(pool->page_table_buckets);
    free(pool->frame_metadata);
    free(pool->page_pool);
    free(pool);
}

// Internal helper to find an unused frame or evict a victim via LRU
static int find_available_frame(BufferPool *pool, size_t *out_frame_id) {
    // 1. Search for an unallocated frame
    for (size_t i = 0; i < pool->pool_size; i++) {
        if (pool->frame_metadata[i].page_id == NOSQLITE_INVALID_PAGE_ID) {
            *out_frame_id = i;
            return NOSQLITE_OK;
        }
    }

    // 2. No free frames available: find a victim via LRU
    size_t victim_frame = 0;
    if (!lru_victim(&pool->lru_list, &victim_frame)) {
        return NOSQLITE_ERR_PERMISSION_DENIED; // Buffer pool is full of pinned pages
    }

    // 3. Flush the victim if dirty before evicting
    if (pool->frame_metadata[victim_frame].is_dirty) {
        int flush_err = page_manager_write(
            pool->page_manager,
            pool->frame_metadata[victim_frame].page_id,
            &pool->page_pool[victim_frame]
        );
        if (flush_err != NOSQLITE_OK) {
            return flush_err;
        }
        pool->frame_metadata[victim_frame].is_dirty = false;
    }

    // 4. Remove victim from page table
    page_table_remove(
        pool->page_table_buckets,
        pool->pool_size,
        pool->frame_metadata[victim_frame].page_id
    );

    *out_frame_id = victim_frame;
    return NOSQLITE_OK;
}

Page *buffer_pool_fetch(BufferPool *pool, uint32_t page_id, int *err) {
    if (pool == NULL) {
        if (err != NULL) *err = NOSQLITE_ERR_PERMISSION_DENIED;
        return NULL;
    }

    size_t frame_id = 0;

    // 1. Check if page is already cached in RAM (Cache Hit)
    if (page_table_lookup(pool->page_table_buckets, pool->pool_size, page_id, &frame_id)) {
        /* Only frames with pin_count == 0 are in the LRU list. */
        if (pool->frame_metadata[frame_id].pin_count == 0) {
            lru_pin(&pool->lru_list, frame_id);
        }
        pool->frame_metadata[frame_id].pin_count++;

        if (err != NULL) *err = NOSQLITE_OK;
        return &pool->page_pool[frame_id];
    }

    // 2. Cache Miss: allocate or evict a frame
    int alloc_err = find_available_frame(pool, &frame_id);
    if (alloc_err != NOSQLITE_OK) {
        if (err != NULL) *err = alloc_err;
        return NULL;
    }

    // 3. Read page contents from disk into the allocated frame
    int read_err = page_manager_read(pool->page_manager, page_id, &pool->page_pool[frame_id]);
    if (read_err != NOSQLITE_OK) {
        // Mark the frame as invalid if disk read fails
        pool->frame_metadata[frame_id].page_id = NOSQLITE_INVALID_PAGE_ID;
        if (err != NULL) *err = read_err;
        return NULL;
    }

    // 4. Update metadata and hash table
    pool->frame_metadata[frame_id].page_id = page_id;
    pool->frame_metadata[frame_id].pin_count = 1;
    pool->frame_metadata[frame_id].is_dirty = false;

    page_table_insert(
        pool->page_table_buckets,
        pool->page_table_nodes,
        pool->pool_size,
        page_id,
        frame_id
    );

    if (err != NULL) *err = NOSQLITE_OK;
    return &pool->page_pool[frame_id];
}

int buffer_pool_unpin(BufferPool *pool, uint32_t page_id, int is_dirty) {
    if (pool == NULL) {
        return NOSQLITE_ERR_PERMISSION_DENIED;
    }

    size_t frame_id = 0;
    if (!page_table_lookup(pool->page_table_buckets, pool->pool_size, page_id, &frame_id)) {
        return NOSQLITE_ERR_PAGE_NOT_FOUND;
    }

    if (pool->frame_metadata[frame_id].pin_count == 0) {
        return NOSQLITE_ERR_PERMISSION_DENIED;
    }

    if (is_dirty) {
        pool->frame_metadata[frame_id].is_dirty = true;
    }

    pool->frame_metadata[frame_id].pin_count--;

    // If no threads/queries are holding this frame, make it eligible for LRU eviction
    if (pool->frame_metadata[frame_id].pin_count == 0) {
        lru_unpin(&pool->lru_list, frame_id);
    }

    return NOSQLITE_OK;
}

Page *buffer_pool_new_page(BufferPool *pool, uint32_t *out_page_id, int *err) {
    if (pool == NULL || out_page_id == NULL) {
        if (err != NULL) *err = NOSQLITE_ERR_PERMISSION_DENIED;
        return NULL;
    }

    size_t frame_id = 0;
    int alloc_err = find_available_frame(pool, &frame_id);
    if (alloc_err != NOSQLITE_OK) {
        if (err != NULL) *err = alloc_err;
        return NULL;
    }

    // Zero out the newly allocated page in RAM
    memset(&pool->page_pool[frame_id], 0, sizeof(Page));

    // Caller passes the new target page_id via pointer or we assign it
    uint32_t new_page_id = *out_page_id;

    // Setup metadata
    pool->frame_metadata[frame_id].page_id = new_page_id;
    pool->frame_metadata[frame_id].pin_count = 1;
    pool->frame_metadata[frame_id].is_dirty = true;

    page_table_insert(
        pool->page_table_buckets,
        pool->page_table_nodes,
        pool->pool_size,
        new_page_id,
        frame_id
    );

    if (err != NULL) *err = NOSQLITE_OK;
    return &pool->page_pool[frame_id];
}

int buffer_pool_flush_page(BufferPool *pool, uint32_t page_id) {
    if (pool == NULL) {
        return NOSQLITE_ERR_PERMISSION_DENIED;
    }

    size_t frame_id = 0;
    if (!page_table_lookup(pool->page_table_buckets, pool->pool_size, page_id, &frame_id)) {
        return NOSQLITE_ERR_PAGE_NOT_FOUND;
    }

    if (pool->frame_metadata[frame_id].is_dirty) {
        int write_err = page_manager_write(
            pool->page_manager,
            page_id,
            &pool->page_pool[frame_id]
        );
        if (write_err != NOSQLITE_OK) {
            return write_err;
        }
        pool->frame_metadata[frame_id].is_dirty = false;
    }

    return NOSQLITE_OK;
}

int buffer_pool_flush_all_pages(BufferPool *pool) {
    if (pool == NULL) {
        return NOSQLITE_ERR_PERMISSION_DENIED;
    }

    for (size_t i = 0; i < pool->pool_size; i++) {
        if (pool->frame_metadata[i].page_id != NOSQLITE_INVALID_PAGE_ID &&
            pool->frame_metadata[i].is_dirty) {

            int write_err = page_manager_write(
                pool->page_manager,
                pool->frame_metadata[i].page_id,
                &pool->page_pool[i]
            );
            if (write_err != NOSQLITE_OK) {
                return write_err;
            }
            pool->frame_metadata[i].is_dirty = false;
        }
    }

    return NOSQLITE_OK;
}