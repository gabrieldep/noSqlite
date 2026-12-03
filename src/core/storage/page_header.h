#ifndef NOSQLITE_PAGE_HEADER_H
#define NOSQLITE_PAGE_HEADER_H

#include <stdint.h>

typedef enum PageType {
    PAGE_TYPE_FREE = 0,    /* deallocated page, linked in the free list */
    PAGE_TYPE_FILE_HEADER, /* page 0 only */
    PAGE_TYPE_CATALOG,     /* collection catalog (slotted) */
    PAGE_TYPE_DATA,        /* collection documents (slotted) */
    PAGE_TYPE_OVERFLOW     /* continuation of a record larger than a page */
} PageType;

#pragma pack(push, 1)

typedef struct PageHeader {
    uint8_t page_type;
    uint8_t flags;
    uint16_t collection_id;
    uint32_t next_page_id;
    uint16_t slot_count;
    uint16_t free_space_end;
} PageHeader;

#pragma pack(pop)

#endif /* NOSQLITE_PAGE_HEADER_H */
