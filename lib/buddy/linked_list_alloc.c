/*
 * linked_list_alloc.c -- first-fit free-list page allocator with coalescing.
 *
 * Fixed version of the original allocator. The original had two critical
 * bugs that corrupted live allocations:
 *
 * 1. split_node_at() set the remainder's prev pointer to the block being
 *    allocated, and did not update the old next node's prev pointer.
 *    delete_node_from_list() then dereferenced these stale pointers,
 *    writing into live user memory.
 *
 * 2. linked_list_free_pages() prepended to the list without setting the
 *    old head's prev pointer, breaking the doubly-linked list invariant.
 *
 * Additionally, the original never coalesced adjacent free blocks, leading
 * to fragmentation. This version coalesces on free and uses address-ordered
 * insertion.
 *
 * The allocator guarantees 512-byte alignment only (not power-of-2 natural
 * alignment). This is sufficient for the current use since the RP2040 has
 * no MMU and fpage encoding round-trips addresses correctly regardless of
 * alignment.
 */

#include <linked_list_alloc.h>
#include <stdint.h>

struct linked_list_node
{
    size_t num_pages;
    struct linked_list_node *next;
    struct linked_list_node *prev;
};

#define PAGE_SIZE LINKED_LIST_ALLOC_PAGE_SIZE

void init_linked_list_alloc_state(struct linked_list_alloc_state *state,
                                  void *base, size_t num_pages)
{
    state->start = base;
    state->page_count = num_pages;
    state->first_free_item = base;
    *state->first_free_item = (struct linked_list_node){
        .num_pages = num_pages, .prev = NULL, .next = NULL};
}

/* Remove a node from the doubly-linked free list.  `link` points to the
 * link that references the node being removed (either
 * &state->first_free_item or &prev->next). */
static void remove_from_list(struct linked_list_alloc_state *state,
                             struct linked_list_node **link)
{
    struct linked_list_node *const target = *link;
    struct linked_list_node *const prev = target->prev;
    struct linked_list_node *const next = target->next;
    if (prev)
        prev->next = next;
    else
        state->first_free_item = next;
    if (next)
        next->prev = prev;
    (void)link;
}

void *linked_list_alloc_pages(struct linked_list_alloc_state *state,
                              size_t num_pages)
{
    if (num_pages == 0)
        return NULL;

    /* Find the first free block large enough (first-fit) */
    struct linked_list_node **link = &state->first_free_item;
    while (*link != NULL && (*link)->num_pages < num_pages)
        link = &(*link)->next;

    if (*link == NULL)
        return NULL;

    struct linked_list_node *const block = *link;
    const size_t block_pages = block->num_pages;
    void *const result = block;

    /* Remove the block from the free list */
    remove_from_list(state, link);

    /* If the block is larger than requested, free the remainder */
    if (block_pages > num_pages)
    {
        void *const remainder = (unsigned char *)result + num_pages * PAGE_SIZE;
        linked_list_free_pages(state, remainder, block_pages - num_pages);
    }

    return result;
}

void linked_list_free_pages(struct linked_list_alloc_state *state, void *base,
                            size_t num_pages)
{
    if (base == NULL || num_pages == 0)
        return;

    const unsigned char *const pool_start = state->start;
    const unsigned char *const pool_end =
        pool_start + state->page_count * PAGE_SIZE;
    const unsigned char *const addr = base;
    const unsigned char *const addr_end = addr + num_pages * PAGE_SIZE;

    /* Basic validation: reject frees outside the pool */
    if (addr < pool_start || addr_end > pool_end)
        return;

    /* Find the insertion point (address-ordered list) */
    struct linked_list_node **link = &state->first_free_item;
    struct linked_list_node *prev = NULL;

    while (*link != NULL && (unsigned char *)*link < addr)
    {
        prev = *link;
        link = &(*link)->next;
    }

    struct linked_list_node *const next = *link;

    /* Check if we can merge with the previous block */
    if (prev != NULL &&
        (unsigned char *)prev + prev->num_pages * PAGE_SIZE == addr)
    {
        /* Merge into previous block */
        prev->num_pages += num_pages;

        /* Now check if we can also merge with the next block */
        if (next != NULL &&
            (unsigned char *)prev + prev->num_pages * PAGE_SIZE ==
                (unsigned char *)next)
        {
            prev->num_pages += next->num_pages;
            prev->next = next->next;
            if (next->next != NULL)
                next->next->prev = prev;
        }
        return;
    }

    /* Check if we can merge with the next block */
    if (next != NULL && addr_end == (unsigned char *)next)
    {
        /* Merge into next block: extend it backwards */
        struct linked_list_node *const new_node =
            (struct linked_list_node *)addr;
        new_node->num_pages = num_pages + next->num_pages;
        new_node->next = next->next;
        new_node->prev = prev;
        if (prev != NULL)
            prev->next = new_node;
        else
            state->first_free_item = new_node;
        if (next->next != NULL)
            next->next->prev = new_node;
        return;
    }

    /* No merge possible: insert a new node */
    struct linked_list_node *const node = (struct linked_list_node *)addr;
    node->num_pages = num_pages;
    node->prev = prev;
    node->next = next;
    if (prev != NULL)
        prev->next = node;
    else
        state->first_free_item = node;
    if (next != NULL)
        next->prev = node;
}

void *linked_list_alloc_pages_aligned(struct linked_list_alloc_state *state,
                                      size_t num_pages, unsigned align_log2)
{
    if (num_pages == 0)
        return NULL;
    /* Alignment in pages; align_log2 is the log2 of the byte
     * alignment and must be >= the page size log2. */
    const size_t align_pages =
        align_log2 > LINKED_LIST_ALLOC_PAGE_SIZE_LOG2
            ? (size_t)1 << (align_log2 - LINKED_LIST_ALLOC_PAGE_SIZE_LOG2)
            : 1;
    const uintptr_t align_bytes = align_pages * PAGE_SIZE;

    /* First-fit over free blocks that contain a sufficiently aligned
     * sub-range. */
    struct linked_list_node **link = &state->first_free_item;
    while (*link != NULL)
    {
        struct linked_list_node *const block = *link;
        const uintptr_t block_start = (uintptr_t)block;
        const size_t block_pages = block->num_pages;
        const uintptr_t aligned =
            (block_start + align_bytes - 1) & ~(align_bytes - 1);
        const size_t skip_pages = (aligned - block_start) / PAGE_SIZE;
        if (skip_pages <= block_pages && skip_pages + num_pages <= block_pages)
        {
            void *const result = (void *)aligned;
            remove_from_list(state, link);
            /* Return the prefix and suffix around the allocation to
             * the free list; linked_list_free_pages coalesces them
             * with adjacent free blocks. */
            if (skip_pages > 0)
                linked_list_free_pages(state, (void *)block_start, skip_pages);
            if (skip_pages + num_pages < block_pages)
                linked_list_free_pages(
                    state, (unsigned char *)result + num_pages * PAGE_SIZE,
                    block_pages - skip_pages - num_pages);
            return result;
        }
        link = &(*link)->next;
    }
    return NULL;
}
