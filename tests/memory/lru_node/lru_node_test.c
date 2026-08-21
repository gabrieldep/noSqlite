#include <criterion/criterion.h>
#include <stdlib.h>

#include "../../../src/core/memory/lru_node/lru_node.h"

#define LRU_NULL ((size_t)-1)

static LRUList lru;
static LRUNode *nodes;

static void setup_lru(size_t pool_size)
{
    nodes = calloc(pool_size, sizeof(LRUNode));
    cr_assert_not_null(nodes);
    lru_init(&lru, nodes, pool_size);
}

static void teardown_lru(void)
{
    free(nodes);
    nodes = NULL;
}

Test(lru_node, init_empty)
{
    setup_lru(4);

    cr_assert_eq(lru.head, LRU_NULL);
    cr_assert_eq(lru.tail, LRU_NULL);

    teardown_lru();
}

Test(lru_node, victim_on_empty_list)
{
    setup_lru(4);

    size_t victim = 99;
    cr_assert_eq(lru_victim(&lru, &victim), false);

    teardown_lru();
}

Test(lru_node, unpin_single_frame)
{
    setup_lru(4);

    lru_unpin(&lru, 1);

    cr_assert_eq(lru.head, 1);
    cr_assert_eq(lru.tail, 1);

    teardown_lru();
}

Test(lru_node, victim_evicts_least_recently_used)
{
    setup_lru(4);

    lru_unpin(&lru, 0);
    lru_unpin(&lru, 1);
    lru_unpin(&lru, 2);

    size_t victim = 99;

    cr_assert_eq(lru_victim(&lru, &victim), true);
    cr_assert_eq(victim, 0);

    cr_assert_eq(lru_victim(&lru, &victim), true);
    cr_assert_eq(victim, 1);

    cr_assert_eq(lru_victim(&lru, &victim), true);
    cr_assert_eq(victim, 2);

    cr_assert_eq(lru.head, LRU_NULL);
    cr_assert_eq(lru.tail, LRU_NULL);

    teardown_lru();
}

Test(lru_node, pin_removes_frame_from_list)
{
    setup_lru(4);

    lru_unpin(&lru, 0);
    lru_unpin(&lru, 1);

    lru_pin(&lru, 1);

    size_t victim = 99;
    cr_assert_eq(lru_victim(&lru, &victim), true);
    cr_assert_eq(victim, 0);

    cr_assert_eq(lru_victim(&lru, &victim), false);

    teardown_lru();
}

Test(lru_node, unpin_after_pin_moves_frame_to_front)
{
    setup_lru(4);

    lru_unpin(&lru, 0);
    lru_unpin(&lru, 1);

    lru_pin(&lru, 1);
    lru_unpin(&lru, 1);

    size_t victim = 99;
    cr_assert_eq(lru_victim(&lru, &victim), true);
    cr_assert_eq(victim, 0);

    teardown_lru();
}

Test(lru_node, pin_head_frame)
{
    setup_lru(4);

    lru_unpin(&lru, 0);
    lru_unpin(&lru, 1);

    lru_pin(&lru, 1);

    cr_assert_eq(lru.head, 0);
    cr_assert_eq(lru.tail, 0);

    teardown_lru();
}

Test(lru_node, pin_on_empty_list_is_noop)
{
    setup_lru(4);

    lru_pin(&lru, 0);

    cr_assert_eq(lru.head, LRU_NULL);
    cr_assert_eq(lru.tail, LRU_NULL);

    teardown_lru();
}
