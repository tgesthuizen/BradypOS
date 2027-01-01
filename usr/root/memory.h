#ifndef BRADYPOS_ROOT_MEMORY_H
#define BRADYPOS_ROOT_MEMORY_H

#include <l4/ipc.h>
#include <l4/thread.h>
#include <stddef.h>

void init_memory_management();
void *alloc_pages(size_t num_pages);
/* Allocates num_pages with the address aligned to 2^align_log2 bytes.
 * Required for mappings that become MPU regions (naturally aligned
 * power-of-two regions). */
void *alloc_pages_aligned(size_t num_pages, unsigned align_log2);
void free_pages(void *base, size_t num_pages);

/* Heap usage in 512-byte pages: pages currently allocated to
 * userspace and the total heap size. Served via ROOT_STATS. */
void mem_stats(unsigned *used_pages, unsigned *total_pages);

void handle_ipc_alloc(L4_msg_tag_t msg_tag, L4_thread_id from);
void handle_ipc_free(L4_msg_tag_t msg_tag, L4_thread_id from);

/* ----- per-thread page ownership tracking ------------------------------
 *
 * Root hands out RAM in two ways: pages for a spawned program's
 * read-write ELF segments (usr/root/exec.c, elf_alloc_rw) and pages
 * granted over IPC via ROOT_ALLOC_MEM (handle_ipc_alloc, used by
 * lib/newlib-bradypos malloc). Both were previously never reclaimed:
 * when a child exited, its segment pages and its outstanding grants
 * leaked until the SRAM heap was exhausted.
 *
 * Every hand-out is recorded in a static table keyed by the owning
 * thread id; mem_reclaim_owner() returns all of a thread's pages to the
 * allocator when the thread exits (root deletes the thread on
 * ROOT_EXIT_NOTIFY first, so no freed page is still in use).
 * ROOT_FREE_MEM is only honored when it matches an outstanding grant
 * record of the caller -- this also prevents double frees and frees of
 * foreign pages from corrupting the page allocator's free list. */

enum mem_record_kind
{
    MEM_RECORD_SEGMENT = 0, /* load_executable() RW segment pages */
    MEM_RECORD_GRANT = 1,   /* ROOT_ALLOC_MEM grant */
};

/* Record a page hand-out. Returns 0 on success, -1 when the table is
 * full (caller must fail the allocation instead of leaking). */
int mem_record_add(L4_thread_id owner, void *base, size_t num_pages,
                   enum mem_record_kind kind);

/* Remove a matching record without freeing (used when the owner returns
 * pages itself via ROOT_FREE_MEM). Returns 1 when a record matched. */
int mem_record_remove(L4_thread_id owner, void *base, size_t num_pages,
                      enum mem_record_kind kind);

/* Free every page recorded for `owner` and drop its records. Returns
 * the number of pages freed. */
unsigned mem_reclaim_owner(L4_thread_id owner);

#endif
