#ifndef BRADYPOS_BUDDY_LINKED_LIST_ALLOC_H
#define BRADYPOS_BUDDY_LINKED_LIST_ALLOC_H

#include <stddef.h>

enum
{

    LINKED_LIST_ALLOC_PAGE_SIZE_LOG2 = 9,
    LINKED_LIST_ALLOC_PAGE_SIZE = 1 << LINKED_LIST_ALLOC_PAGE_SIZE_LOG2,
};

struct linked_list_node;

struct linked_list_alloc_state
{
    void *start;
    size_t page_count;
    struct linked_list_node *first_free_item;
};

void init_linked_list_alloc_state(struct linked_list_alloc_state *state,
                                  void *start, size_t page_count);
void *linked_list_alloc_pages(struct linked_list_alloc_state *state,
                              size_t num_pages);
/* Allocates num_pages with the returned address aligned to
 * 2^align_log2 bytes (align_log2 >= LINKED_LIST_ALLOC_PAGE_SIZE_LOG2).
 * Required for MPU regions, which must be naturally aligned to their
 * power-of-two size. Returns NULL when no free block contains a
 * sufficiently aligned sub-range. */
void *linked_list_alloc_pages_aligned(struct linked_list_alloc_state *state,
                                      size_t num_pages, unsigned align_log2);
void linked_list_free_pages(struct linked_list_alloc_state *state, void *base,
                            size_t num_pages);

#endif
