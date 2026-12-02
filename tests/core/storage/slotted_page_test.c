#include <criterion/criterion.h>
#include <string.h>

#include "core/storage/slotted_page.h"
#include "errors/storage_error.h"

static void fresh(Page *page)
{
    sp_init(page, PAGE_TYPE_DATA, 7);
}

static void expect_record(const Page *page, uint16_t slot, const char *text)
{
    const uint8_t *data;
    uint16_t len;
    cr_assert_eq(sp_get(page, slot, &data, &len), NOSQLITE_OK);
    cr_assert_eq(len, strlen(text));
    cr_assert_eq(memcmp(data, text, len), 0);
}

Test(slotted_page, init_sets_header)
{
    Page page;
    fresh(&page);
    const PageHeader *h = page_get_header_const(&page);
    cr_assert_eq(h->page_type, PAGE_TYPE_DATA);
    cr_assert_eq(h->collection_id, 7);
    cr_assert_eq(h->slot_count, 0);
    cr_assert_eq(h->free_space_end, NOSQLITE_PAGE_SIZE);
    cr_assert_eq(sp_free_space(&page), NOSQLITE_PAGE_SIZE - sizeof(PageHeader));
}

Test(slotted_page, insert_and_get_multiple_records)
{
    Page page;
    fresh(&page);
    uint16_t a, b, c;
    cr_assert_eq(sp_insert(&page, "alpha", 5, &a), NOSQLITE_OK);
    cr_assert_eq(sp_insert(&page, "beta", 4, &b), NOSQLITE_OK);
    cr_assert_eq(sp_insert(&page, "gamma", 5, &c), NOSQLITE_OK);
    cr_assert_eq(a, 0);
    cr_assert_eq(b, 1);
    cr_assert_eq(c, 2);
    expect_record(&page, a, "alpha");
    expect_record(&page, b, "beta");
    expect_record(&page, c, "gamma");
    cr_assert_eq(sp_live_count(&page), 3);
    /* 3 slots + 14 payload bytes consumed */
    cr_assert_eq(sp_free_space(&page), NOSQLITE_PAGE_SIZE - sizeof(PageHeader) - 3 * sizeof(PageSlot) - 14);
}

Test(slotted_page, empty_record_is_allowed)
{
    Page page;
    fresh(&page);
    uint16_t slot;
    cr_assert_eq(sp_insert(&page, NULL, 0, &slot), NOSQLITE_OK);
    const uint8_t *data;
    uint16_t len = 99;
    cr_assert_eq(sp_get(&page, slot, &data, &len), NOSQLITE_OK);
    cr_assert_eq(len, 0);
}

Test(slotted_page, max_size_record_fits_exactly)
{
    Page page;
    fresh(&page);
    static uint8_t big[SP_MAX_RECORD_SIZE + 1];
    memset(big, 'x', sizeof(big));
    uint16_t slot;
    cr_assert_eq(sp_insert(&page, big, SP_MAX_RECORD_SIZE + 1, &slot), NOSQLITE_ERR_NO_SPACE);
    cr_assert_eq(sp_insert(&page, big, SP_MAX_RECORD_SIZE, &slot), NOSQLITE_OK);
    cr_assert_eq(sp_free_space(&page), 0);
    cr_assert_eq(sp_insert(&page, "a", 1, &slot), NOSQLITE_ERR_NO_SPACE);
}

Test(slotted_page, page_full_returns_no_space)
{
    Page page;
    fresh(&page);
    uint8_t rec[100];
    memset(rec, 'r', sizeof(rec));
    uint16_t slot;
    int inserted = 0;
    while (sp_insert(&page, rec, sizeof(rec), &slot) == NOSQLITE_OK) {
        inserted++;
    }
    cr_assert_eq(inserted, (NOSQLITE_PAGE_SIZE - (int)sizeof(PageHeader)) / (100 + (int)sizeof(PageSlot)));
    cr_assert_eq(sp_insert(&page, rec, sizeof(rec), &slot), NOSQLITE_ERR_NO_SPACE);
}

Test(slotted_page, delete_marks_slot_and_reuses_it)
{
    Page page;
    fresh(&page);
    uint16_t a, b, c, again;
    sp_insert(&page, "one", 3, &a);
    sp_insert(&page, "two", 3, &b);
    sp_insert(&page, "three", 5, &c);

    cr_assert_eq(sp_delete(&page, b), NOSQLITE_OK);
    const uint8_t *data;
    uint16_t len;
    cr_assert_eq(sp_get(&page, b, &data, &len), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(sp_delete(&page, b), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(sp_live_count(&page), 2);

    cr_assert_eq(sp_insert(&page, "four", 4, &again), NOSQLITE_OK);
    cr_assert_eq(again, b);
    expect_record(&page, a, "one");
    expect_record(&page, b, "four");
    expect_record(&page, c, "three");
}

Test(slotted_page, trailing_deletes_release_slots)
{
    Page page;
    fresh(&page);
    uint16_t a, b;
    sp_insert(&page, "one", 3, &a);
    sp_insert(&page, "two", 3, &b);
    sp_delete(&page, b);
    cr_assert_eq(sp_slot_count(&page), 1);
    sp_delete(&page, a);
    cr_assert_eq(sp_slot_count(&page), 0);
    cr_assert_eq(page_get_header_const(&page)->free_space_end, NOSQLITE_PAGE_SIZE);
}

Test(slotted_page, get_out_of_range_is_not_found)
{
    Page page;
    fresh(&page);
    const uint8_t *data;
    uint16_t len;
    cr_assert_eq(sp_get(&page, 0, &data, &len), NOSQLITE_ERR_NOT_FOUND);
    cr_assert_eq(sp_delete(&page, 5), NOSQLITE_ERR_NOT_FOUND);
}

Test(slotted_page, compaction_preserves_records_and_frees_space)
{
    Page page;
    fresh(&page);
    uint8_t rec[500];
    uint16_t slots[8];
    for (int i = 0; i < 8; i++) {
        memset(rec, 'a' + i, sizeof(rec));
        cr_assert_eq(sp_insert(&page, rec, sizeof(rec), &slots[i]), NOSQLITE_OK);
    }
    cr_assert_lt(sp_free_space(&page), 500);

    sp_delete(&page, slots[1]);
    sp_delete(&page, slots[3]);
    cr_assert_lt(sp_free_space(&page), 500); /* fragmented: not contiguous */
    cr_assert_geq(sp_total_free_space(&page), 1000);

    sp_compact(&page);
    cr_assert_geq(sp_free_space(&page), 1000);

    for (int i = 0; i < 8; i++) {
        if (i == 1 || i == 3) {
            continue;
        }
        const uint8_t *data;
        uint16_t len;
        cr_assert_eq(sp_get(&page, slots[i], &data, &len), NOSQLITE_OK);
        cr_assert_eq(len, 500);
        for (int k = 0; k < 500; k++) {
            cr_assert_eq(data[k], 'a' + i);
        }
    }
}

Test(slotted_page, insert_compacts_automatically_when_fragmented)
{
    Page page;
    fresh(&page);
    uint8_t rec[1000];
    uint16_t s0, s1, s2, big_slot;
    memset(rec, 'a', sizeof(rec));
    cr_assert_eq(sp_insert(&page, rec, sizeof(rec), &s0), NOSQLITE_OK);
    cr_assert_eq(sp_insert(&page, rec, sizeof(rec), &s1), NOSQLITE_OK);
    cr_assert_eq(sp_insert(&page, rec, sizeof(rec), &s2), NOSQLITE_OK);
    sp_delete(&page, s0);
    sp_delete(&page, s2);

    /* Contiguous space is < 1500, but total free space is enough. */
    uint8_t big[1500];
    memset(big, 'z', sizeof(big));
    cr_assert_eq(sp_insert(&page, big, sizeof(big), &big_slot), NOSQLITE_OK);

    const uint8_t *data;
    uint16_t len;
    cr_assert_eq(sp_get(&page, s1, &data, &len), NOSQLITE_OK);
    cr_assert_eq(len, 1000);
    cr_assert_eq(data[0], 'a');
    cr_assert_eq(sp_get(&page, big_slot, &data, &len), NOSQLITE_OK);
    cr_assert_eq(len, 1500);
    cr_assert_eq(data[1499], 'z');
}

Test(slotted_page, corrupted_header_is_rejected)
{
    Page page;
    fresh(&page);
    page_get_header(&page)->slot_count = 60000;
    uint16_t slot;
    const uint8_t *data;
    uint16_t len;
    cr_assert_eq(sp_insert(&page, "x", 1, &slot), NOSQLITE_ERR_FILE_CORRUPTED);
    cr_assert_eq(sp_get(&page, 0, &data, &len), NOSQLITE_ERR_FILE_CORRUPTED);
}

Test(slotted_page, corrupted_slot_offset_is_rejected)
{
    Page page;
    fresh(&page);
    uint16_t slot;
    sp_insert(&page, "abc", 3, &slot);
    PageSlot *s = (PageSlot *)(page.bytes + sizeof(PageHeader));
    s->offset = NOSQLITE_PAGE_SIZE - 1; /* size 3 would overflow the page */
    const uint8_t *data;
    uint16_t len;
    cr_assert_eq(sp_get(&page, slot, &data, &len), NOSQLITE_ERR_FILE_CORRUPTED);
}

Test(slotted_page, null_arguments)
{
    Page page;
    fresh(&page);
    uint16_t slot;
    cr_assert_eq(sp_insert(&page, NULL, 5, &slot), NOSQLITE_ERR_INVALID_ARGUMENT);
    cr_assert_eq(sp_insert(&page, "x", 1, NULL), NOSQLITE_ERR_INVALID_ARGUMENT);
}
