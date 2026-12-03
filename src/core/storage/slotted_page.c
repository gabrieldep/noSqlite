#include "slotted_page.h"

#include <string.h>

#include "../../errors/storage_error.h"

#define SP_HEADER_SIZE ((uint16_t)sizeof(PageHeader))
#define SP_SLOT_SIZE ((uint16_t)sizeof(PageSlot))

static PageSlot *slot_at(Page *page, uint16_t i) {
    return (PageSlot *)(page->bytes + SP_HEADER_SIZE + (size_t)i * SP_SLOT_SIZE);
}

static const PageSlot *slot_at_const(const Page *page, uint16_t i) {
    return (const PageSlot *)(page->bytes + SP_HEADER_SIZE + (size_t)i * SP_SLOT_SIZE);
}

static size_t slot_array_end(const PageHeader *h) {
    return (size_t)SP_HEADER_SIZE + (size_t)h->slot_count * SP_SLOT_SIZE;
}

void sp_init(Page *page, uint8_t page_type, uint16_t collection_id) {
    memset(page->bytes, 0, NOSQLITE_PAGE_SIZE);
    PageHeader *h = page_get_header(page);
    h->page_type = page_type;
    h->collection_id = collection_id;
    h->next_page_id = 0;
    h->slot_count = 0;
    h->free_space_end = NOSQLITE_PAGE_SIZE;
}

int sp_validate(const Page *page) {
    const PageHeader *h = page_get_header_const(page);
    if (h->free_space_end > NOSQLITE_PAGE_SIZE) {
        return 0;
    }
    size_t slots_end = slot_array_end(h);
    if (slots_end > NOSQLITE_PAGE_SIZE || slots_end > h->free_space_end) {
        return 0;
    }
    return 1;
}

uint16_t sp_slot_count(const Page *page) {
    return page_get_header_const(page)->slot_count;
}

uint16_t sp_live_count(const Page *page) {
    const PageHeader *h = page_get_header_const(page);
    uint16_t live = 0;
    for (uint16_t i = 0; i < h->slot_count; i++) {
        if (slot_at_const(page, i)->offset != 0) {
            live++;
        }
    }
    return live;
}

uint16_t sp_free_space(const Page *page) {
    const PageHeader *h = page_get_header_const(page);
    size_t slots_end = slot_array_end(h);
    if (h->free_space_end <= slots_end) {
        return 0;
    }
    return (uint16_t)(h->free_space_end - slots_end);
}

uint16_t sp_total_free_space(const Page *page) {
    const PageHeader *h = page_get_header_const(page);
    size_t used = slot_array_end(h);
    for (uint16_t i = 0; i < h->slot_count; i++) {
        const PageSlot *s = slot_at_const(page, i);
        if (s->offset != 0) {
            used += s->size;
        }
    }
    if (used >= NOSQLITE_PAGE_SIZE) {
        return 0;
    }
    return (uint16_t)(NOSQLITE_PAGE_SIZE - used);
}

void sp_compact(Page *page) {
    PageHeader *h = page_get_header(page);
    Page snapshot;
    memcpy(snapshot.bytes, page->bytes, NOSQLITE_PAGE_SIZE);

    uint16_t end = NOSQLITE_PAGE_SIZE;
    for (uint16_t i = 0; i < h->slot_count; i++) {
        PageSlot *s = slot_at(page, i);
        if (s->offset == 0) {
            continue;
        }
        end = (uint16_t)(end - s->size);
        memcpy(page->bytes + end, snapshot.bytes + s->offset, s->size);
        s->offset = end;
    }
    h->free_space_end = end;
}

int sp_insert(Page *page, const void *data, uint16_t len, uint16_t *out_slot) {
    if (page == NULL || (data == NULL && len > 0) || out_slot == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    if (len > SP_MAX_RECORD_SIZE || !sp_validate(page)) {
        return len > SP_MAX_RECORD_SIZE ? NOSQLITE_ERR_NO_SPACE : NOSQLITE_ERR_FILE_CORRUPTED;
    }

    PageHeader *h = page_get_header(page);

    /* Look for a deleted slot to reuse. */
    uint16_t slot = h->slot_count;
    for (uint16_t i = 0; i < h->slot_count; i++) {
        if (slot_at(page, i)->offset == 0) {
            slot = i;
            break;
        }
    }
    int reuse = (slot < h->slot_count);
    size_t needed = (size_t)len + (reuse ? 0 : SP_SLOT_SIZE);

    if (sp_free_space(page) < needed) {
        if (sp_total_free_space(page) < needed) {
            return NOSQLITE_ERR_NO_SPACE;
        }
        sp_compact(page);
    }

    uint16_t offset = (uint16_t)(h->free_space_end - len);
    if (len > 0) {
        memcpy(page->bytes + offset, data, len);
    }
    h->free_space_end = offset;
    if (!reuse) {
        h->slot_count++;
    }
    PageSlot *s = slot_at(page, slot);
    s->offset = offset;
    s->size = len;

    *out_slot = slot;
    return NOSQLITE_OK;
}

int sp_get(const Page *page, uint16_t slot, const uint8_t **out_data, uint16_t *out_len) {
    if (page == NULL || out_data == NULL || out_len == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    if (!sp_validate(page)) {
        return NOSQLITE_ERR_FILE_CORRUPTED;
    }
    const PageHeader *h = page_get_header_const(page);
    if (slot >= h->slot_count) {
        return NOSQLITE_ERR_NOT_FOUND;
    }
    const PageSlot *s = slot_at_const(page, slot);
    if (s->offset == 0) {
        return NOSQLITE_ERR_NOT_FOUND;
    }
    if (s->offset < slot_array_end(h) || (size_t)s->offset + s->size > NOSQLITE_PAGE_SIZE) {
        return NOSQLITE_ERR_FILE_CORRUPTED;
    }
    *out_data = page->bytes + s->offset;
    *out_len = s->size;
    return NOSQLITE_OK;
}

int sp_update(Page *page, uint16_t slot, const void *data, uint16_t len) {
    if (page == NULL || (data == NULL && len > 0)) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    if (!sp_validate(page)) {
        return NOSQLITE_ERR_FILE_CORRUPTED;
    }
    PageHeader *h = page_get_header(page);
    if (slot >= h->slot_count || slot_at(page, slot)->offset == 0) {
        return NOSQLITE_ERR_NOT_FOUND;
    }
    PageSlot *s = slot_at(page, slot);
    if (len <= s->size) {
        /* Shrinking: overwrite in place; the tail is reclaimed by compaction. */
        if (len > 0) {
            memcpy(page->bytes + s->offset, data, len);
        }
        s->size = len;
        return NOSQLITE_OK;
    }
    /* Growing: the old copy's bytes count as free space. */
    if ((size_t)sp_total_free_space(page) + s->size < len) {
        return NOSQLITE_ERR_NO_SPACE;
    }
    if (sp_free_space(page) < len) {
        s->offset = 0; /* drop the old copy so compaction reclaims it */
        s->size = 0;
        sp_compact(page);
    }
    uint16_t offset = (uint16_t)(h->free_space_end - len);
    memcpy(page->bytes + offset, data, len);
    h->free_space_end = offset;
    s->offset = offset;
    s->size = len;
    return NOSQLITE_OK;
}

int sp_delete(Page *page, uint16_t slot) {
    if (page == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    if (!sp_validate(page)) {
        return NOSQLITE_ERR_FILE_CORRUPTED;
    }
    PageHeader *h = page_get_header(page);
    if (slot >= h->slot_count || slot_at(page, slot)->offset == 0) {
        return NOSQLITE_ERR_NOT_FOUND;
    }
    PageSlot *s = slot_at(page, slot);
    s->offset = 0;
    s->size = 0;

    while (h->slot_count > 0 && slot_at(page, (uint16_t)(h->slot_count - 1))->offset == 0) {
        h->slot_count--;
    }
    if (h->slot_count == 0) {
        h->free_space_end = NOSQLITE_PAGE_SIZE;
    }
    return NOSQLITE_OK;
}
