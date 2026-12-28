#ifndef BRADYPOS_KERN_MEMORY_H
#define BRADYPOS_KERN_MEMORY_H

#include <l4/space.h>
#include <stdbool.h>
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

/* One entry of an address space's mapping list. Maps 1:1 onto an MPU
 * region: L4 fpages are power-of-two sized and (when constructed
 * correctly) naturally aligned, so each mapping is programmed as
 * exactly one MPU region at context switch. `rights` holds L4 rwx
 * bits (L4_readable/L4_writable/L4_executable). */
struct as_mapping
{
    unsigned base;
    unsigned size_log2;
    unsigned rights;
};

/* Maximum mappings per address space = MPU region count (RP2040: 8).
 * Baseline demand per program: rox flash window + rw block + KIP = 3,
 * leaving room for ROOT_ALLOC_MEM/mmap grants. */
#define AS_MAX_MAPPINGS 8

struct as_t
{
    unsigned ref_count;
    L4_fpage_t utcb_page;
    struct tcb_t *first_thread;
    /* Privileged address spaces (the root task's AS) run with
     * CONTROL.nPRIV=0 and keep full hardware access via the MPU
     * background region; their mappings are not tracked (they need no
     * regions). All other address spaces run unprivileged and are
     * restricted to the regions programmed from this list. */
    bool privileged;
    struct as_mapping mappings[AS_MAX_MAPPINGS];
    unsigned mapping_count;
};

void init_memory();
/* Creates an address space owned by `owner`, or NULL when the
 * address-space pool is exhausted (recoverable error, not a panic). */
struct as_t *create_as(struct tcb_t *owner);

/* --- address-space mapping list (L4 X.2 §5.2/§5.3/§4.2 side effects) --- */

/* Add a mapping to the address space, applying L4 X.2 map semantics:
 * identical existing mappings get their rights OR-ed (extension, never
 * revocation), conflicting (overlapping) entries are implicitly
 * unmapped, entries contained in the new mapping with subset rights
 * are dropped, and a new mapping already covered by an existing entry
 * with superset rights is a no-op. Privileged address spaces are not
 * tracked (no-op). Returns 0 on success, -1 when the mapping is
 * malformed (not power-of-two sized/aligned) or the mapping list is
 * full (MPU region budget exhausted). */
int as_map(struct as_t *as, unsigned base, unsigned size_log2, unsigned rights);

/* Revoke the rights in `revoke` (L4 rwx bits) from all mappings
 * overlapping [base, base + 2^size_log2); entries whose rights drop to
 * zero are removed. Partial overlaps revoke on the whole entry
 * (documented approximation). No-op on privileged address spaces. */
void as_revoke(struct as_t *as, unsigned base, unsigned size_log2,
               unsigned revoke);

/* Find the mapping containing `addr`, or NULL. */
const struct as_mapping *as_find_mapping(const struct as_t *as, unsigned addr);

/* Rights the address space has on the fpage [base, 2^size_log2):
 * the rights of the single mapping containing the whole fpage, or 0
 * when no single mapping covers it. Privileged address spaces have
 * full rights on everything. */
unsigned as_rights_on(const struct as_t *as, unsigned base, unsigned size_log2);

/* Revoke rights on [base, 2^size_log2) in every allocated address
 * space except `skip` (NULL skips none). Used by the unmap syscall. */
void as_revoke_all(unsigned base, unsigned size_log2, unsigned revoke,
                   const struct as_t *skip);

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
 * (ref_count dropped to 0 in delete_thread); also drops its mapping
 * list (MPU region budget). */
void free_as(struct as_t *as);

#endif
