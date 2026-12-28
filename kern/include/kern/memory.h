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
struct as_t;

/* One entry of an address space's mapping list. Maps 1:1 onto an MPU
 * region: L4 fpages are power-of-two sized and (when constructed
 * correctly) naturally aligned, so each mapping is programmed as
 * exactly one MPU region at context switch. `rights` holds L4 rwx
 * bits (L4_readable/L4_writable/L4_executable).
 *
 * Provenance (L4 X.2 §4.2 recursive unmap): `mapper_as` is the address
 * space that mapped this entry in (NULL for kernel-established mappings
 * — space_control KIP/UTCB areas record the configuring caller — and
 * for orphaned entries whose mapper AS was freed; orphaned entries are
 * never cascade-revoked, a safe-direction under-revocation).
 * `snd_base` is the source address the mapper sent from. Rights
 * extension by re-mapping is only applied when base, size, mapper AND
 * snd_base all match (the "very same mapping" of L4 X.2 §5.2). */
struct as_mapping
{
    unsigned base;
    unsigned size_log2;
    unsigned rights;
    struct as_t *mapper_as;
    unsigned snd_base;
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
    struct as_mapping mappings[AS_MAX_MAPPINGS];
    unsigned mapping_count;
};

/* L4 X.2 p.7 (Notation, "Privileged Threads"): "Any thread belonging to
 * the same address space as one of the initial threads created by the
 * kernel upon boot-time are treated as privileged." In BradypOS the
 * initial threads are the kernel threads (as == NULL) and the root
 * task; the root task's address space is recorded via as_set_initial()
 * when space_control first assigns it. Privileged address spaces run
 * with CONTROL.nPRIV=0 and keep full hardware access via the MPU
 * background region; their mappings are not tracked (they need no
 * regions). All other address spaces run unprivileged and are
 * restricted to the regions programmed from their mapping list. This
 * predicate replaces the former per-AS `privileged` flag with the
 * spec's definition (issue #52). */
bool as_is_privileged(const struct as_t *as);
/* Records the initial boot-time address space (the root task's AS).
 * Called from space_control when the root task's AS is created. */
void as_set_initial(struct as_t *as);

/* L4 X.2 §2 (p.4): the kernel-interface page "can not be unmapped".
 * Returns true when [base, base + 2^size_log2) overlaps the KIP. */
bool memory_range_overlaps_kip(unsigned base, unsigned size_log2);

void init_memory();
/* Creates an address space owned by `owner`, or NULL when the
 * address-space pool is exhausted (recoverable error, not a panic). */
struct as_t *create_as(struct tcb_t *owner);

/* --- address-space mapping list (L4 X.2 §5.2/§5.3/§4.2 side effects) --- */

/* Add a mapping to the address space, applying L4 X.2 map semantics:
 * the very same existing mapping (same base, size, mapper AND
 * snd_base) gets its rights OR-ed (extension, never revocation),
 * conflicting (overlapping) entries are implicitly unmapped, entries
 * contained in the new mapping with subset rights are dropped, and a
 * new mapping already covered by an existing entry with superset
 * rights is a no-op (its provenance is not recorded — safe-direction
 * under-revocation). `mapper_as`/`snd_base` record the provenance used
 * by as_unmap_recursive (NULL mapper = kernel-established, never
 * cascade-revoked). Privileged address spaces are not tracked (no-op).
 * Returns 0 on success, -1 when the mapping is malformed (not
 * power-of-two sized/aligned) or the mapping list is full (MPU region
 * budget exhausted). */
int as_map(struct as_t *as, unsigned base, unsigned size_log2, unsigned rights,
           struct as_t *mapper_as, unsigned snd_base);

/* Revoke the rights in `revoke` (L4 rwx bits) from the overlap of
 * [base, base + 2^size_log2) with all mappings in `as`. Entries fully
 * contained in the revoke range lose the rights on the whole entry;
 * entries partially overlapped are split into power-of-two chunks so
 * that only the overlapping chunks lose the revoked rights (L4 X.2
 * §4.2). When a split would exceed the MPU region budget or produce
 * a chunk below the 512-byte minimum fpage size, the entry falls back
 * to whole-entry bit clearing (safe-direction over-revocation).
 * No-op on privileged address spaces. */
void as_revoke(struct as_t *as, unsigned base, unsigned size_log2,
               unsigned revoke);

/* Find the mapping containing `addr`, or NULL. */
const struct as_mapping *as_find_mapping(const struct as_t *as, unsigned addr);

/* Rights the address space has on the fpage [base, 2^size_log2):
 * the rights of the single mapping containing the whole fpage, or 0
 * when no single mapping covers it. Privileged address spaces have
 * full rights on everything. */
unsigned as_rights_on(const struct as_t *as, unsigned base, unsigned size_log2);

/* Spec-conformant recursive unmap (L4 X.2 §4.2): revoke `rights` on
 * [base, 2^size_log2) in every address space holding a mapping DERIVED
 * from `source`'s mappings (directly or transitively through the
 * mapper_as provenance chain), instead of scanning all address spaces
 * blindly. `source`'s own entries are revoked only when include_self
 * (control bit f); with f=0 the source AS remains unchanged. Partial
 * overlaps are handled by splitting entries into power-of-two chunks
 * (issue #57). The cascade is range-limited to the given fpage and
 * terminates because every pass revokes at least one entry (bounded
 * by the total entry count). Orphaned (NULL-mapper) entries are never
 * cascade-revoked. No-op on privileged address spaces. */
void as_unmap_recursive(struct as_t *source, unsigned base, unsigned size_log2,
                        unsigned rights, bool include_self);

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
