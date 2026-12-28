#ifndef BRADYPOS_KERN_MEMORY_H
#define BRADYPOS_KERN_MEMORY_H

#include <l4/space.h>
#include <stdint.h>

enum mempool_type
{
    MEMPOOL_RAM,
    MEMPOOL_FAST_RAM,
    MEMPOOL_MEMIO,
    MEMPOOL_UNKNOWN,
};

enum mempool_flags
{
    MP_R = 1 << 0,
    MP_W = 1 << 1,
    MP_X = 1 << 2,
};

struct mempool
{
    const char *name;
    uintptr_t start;
    uintptr_t end;

    enum mempool_type type;
    // Populated with values from enum mempool_flags
    unsigned flags;
};

/**
 * @brief Contains all memory pools
 *
 */
extern const struct mempool mempools[];

struct tcb_t;

struct as_t
{
    unsigned ref_count;
    L4_fpage_t utcb_page;
    struct tcb_t *first_thread;
};

void init_memory();
struct as_t *create_as(struct tcb_t *owner);

/* --- AS thread sibling list --------------------------------------------- */

/* Link `tcb` into `as`'s thread sibling list (the list walked by
 * AS-wide operations such as the local/anylocal IPC partner searches),
 * appended at the tail so the relative order of the threads already in
 * the list is preserved. `tcb->as` must already be `as`. */
void as_add_thread(struct as_t *as, struct tcb_t *tcb);

/* Unlink `tcb` from `as`'s thread sibling list, fixing up as->first_thread
 * when `tcb` is the head, and clear `tcb`'s sibling pointers. `tcb->as`
 * must still be `as`. */
void as_remove_thread(struct as_t *as, struct tcb_t *tcb);

/* Recycle an address-space slot whose last thread has been deleted
 * (ref_count dropped to 0 in delete_thread). */
void free_as(struct as_t *as);

#endif
