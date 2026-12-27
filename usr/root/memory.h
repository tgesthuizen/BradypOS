#ifndef BRADYPOS_ROOT_MEMORY_H
#define BRADYPOS_ROOT_MEMORY_H

#include <l4/ipc.h>
#include <stddef.h>

void init_memory_management();
void *alloc_pages(size_t num_pages);
/* Allocates num_pages with the address aligned to 2^align_log2 bytes.
 * Required for mappings that become MPU regions (naturally aligned
 * power-of-two regions). */
void *alloc_pages_aligned(size_t num_pages, unsigned align_log2);
void free_pages(void *base, size_t num_pages);

void handle_ipc_alloc(L4_msg_tag_t msg_tag);
void handle_ipc_free(L4_msg_tag_t msg_tag);

#endif
