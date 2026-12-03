#ifndef NOSQLITE_SLOTTED_PAGE_H
#define NOSQLITE_SLOTTED_PAGE_H

#include <stdint.h>

#include "page.h"

/*
 * Slotted page layout (4096 bytes):
 *
 *   [PageHeader][Slot 0][Slot 1]... free space ...[record N]...[record 1][record 0]
 *
 * The slot array grows forward, record payloads grow backward from the end of
 * the page. A slot with offset == 0 is deleted (offset 0 is always occupied by
 * the header, so it can never be a valid record offset).
 */

#pragma pack(push, 1)
typedef struct PageSlot {
    uint16_t offset;
    uint16_t size;
} PageSlot;
#pragma pack(pop)

#define SP_MAX_RECORD_SIZE \
    (NOSQLITE_PAGE_SIZE - sizeof(PageHeader) - sizeof(PageSlot))

/* Formats a zeroed page as an empty slotted page. */
void sp_init(Page *page, uint8_t page_type, uint16_t collection_id);

/* Inserts a record. Reuses a deleted slot when available and compacts the
 * page if the free space is fragmented. Returns NOSQLITE_ERR_NO_SPACE if it
 * does not fit. */
int sp_insert(Page *page, const void *data, uint16_t len, uint16_t *out_slot);

/* Gives a pointer into the page (valid until the next modification). */
int sp_get(const Page *page, uint16_t slot, const uint8_t **out_data, uint16_t *out_len);

/* Marks a slot as deleted. Trailing deleted slots are released. */
int sp_delete(Page *page, uint16_t slot);

/* Replaces the record in `slot` and keeps its slot number, compacting the
 * page if needed. Returns NOSQLITE_ERR_NO_SPACE, leaving the page untouched,
 * when the new record does not fit. `data` must not point into the page. */
int sp_update(Page *page, uint16_t slot, const void *data, uint16_t len);

/* Moves all live records to the end of the page, removing fragmentation. */
void sp_compact(Page *page);

/* Number of slots in the slot array (including deleted ones). */
uint16_t sp_slot_count(const Page *page);

/* Number of live (non-deleted) records. */
uint16_t sp_live_count(const Page *page);

/* Contiguous free bytes between the slot array and the payload area. */
uint16_t sp_free_space(const Page *page);

/* Free bytes that would be available after compaction. */
uint16_t sp_total_free_space(const Page *page);

/* Returns non-zero if the header/slots of this page are structurally sane. */
int sp_validate(const Page *page);

#endif /* NOSQLITE_SLOTTED_PAGE_H */
