#include <kern/debug.h>
#include <kern/memory.h>
#include <kern/mpu.h>
#include <kern/platform.h>
#include <kern/thread.h>
#include <l4/errors.h>
#include <l4/kip.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <stddef.h>

extern L4_kip_t the_kip;
L4_fpage_t kip_fpage;

enum
{
    MAX_ADDRESS_SPACES = 16
};

static struct as_t as_pool[MAX_ADDRESS_SPACES];
static unsigned as_allocated;

/* The initial boot-time address space (the root task's AS), recorded
 * by as_set_initial() when space_control creates it. See the
 * as_is_privileged() declaration in kern/include/kern/memory.h for the
 * L4 X.2 p.7 citation. */
static struct as_t *initial_as;

void as_set_initial(struct as_t *as) { initial_as = as; }

/* L4 X.2 §2 (p.4): the kernel-interface page "is not mapped by a
 * pager, can not be mapped or granted to another address space and can
 * not be unmapped." The KIP is recorded in kip_fpage (set by
 * init_memory); any unmap fpage overlapping it must be refused. */
bool memory_range_overlaps_kip(unsigned base, unsigned size_log2)
{
    const unsigned kip_base = L4_address(kip_fpage);
    const unsigned kip_size_log2 = L4_size_log2(kip_fpage);
    const unsigned end_a = base + (1u << size_log2);
    const unsigned end_b = kip_base + (1u << kip_size_log2);
    return base < end_b && kip_base < end_a;
}

bool as_is_privileged(const struct as_t *as)
{
    return as == NULL || as == initial_as;
}

void init_memory()
{
    kip_fpage =
        L4_fpage_add_rights(L4_fpage_log2((unsigned)&the_kip, 10), L4_readable);
    as_allocated = 0;
    mpu_init();
}

static unsigned alloc_as()
{
    unsigned i;
    for (i = 0; i < MAX_ADDRESS_SPACES; ++i)
    {
        if (!(as_allocated & (1 << i)))
        {
            as_allocated |= (1 << i);
            break;
        }
    }
    return i;
}

/* --- AS thread sibling list --------------------------------------------- */

/* Every address space maintains a doubly-linked list of the threads
 * living in it, headed by as->first_thread and chained via
 * tcb->next_sibling/prev_sibling. AS-wide operations (local/anylocal
 * IPC partner searches in kern/syscall/ipc.c) walk this list, so every
 * insertion, removal and address-space move must keep the head pointer
 * and the back-links consistent. A thread with tcb->as == NULL is in
 * no list and must carry NULL sibling pointers.
 *
 * The list order is observable: the any/anylocal IPC partner walks take
 * the FIRST viable match. (find_ipc_partner_local formerly matched local
 * ids coarsely via L4_same_threads -- thread number, id >> 14, so UTCB
 * addresses within one 16 KiB block collided; it now matches the UTCB
 * address exactly, see kern/syscall/ipc.c.) Insertion therefore still
 * preserves the relative order of the threads already in the list:
 * as_add_thread appends at the tail, and the thread_control create
 * path keeps its historical insert-after-the-space-specifier position. */

void as_add_thread(struct as_t *as, struct tcb_t *tcb)
{
    kassert(as != NULL && tcb != NULL && tcb->as == as);
    tcb->next_sibling = NULL;
    tcb->prev_sibling = NULL;
    if (as->first_thread == NULL)
    {
        as->first_thread = tcb;
        return;
    }
    struct tcb_t *tail = as->first_thread;
    while (tail->next_sibling != NULL)
        tail = tail->next_sibling;
    tail->next_sibling = tcb;
    tcb->prev_sibling = tail;
}

void as_remove_thread(struct as_t *as, struct tcb_t *tcb)
{
    kassert(as != NULL && tcb != NULL && tcb->as == as);
    if (tcb->prev_sibling != NULL)
        tcb->prev_sibling->next_sibling = tcb->next_sibling;
    else
        as->first_thread = tcb->next_sibling;
    if (tcb->next_sibling != NULL)
        tcb->next_sibling->prev_sibling = tcb->prev_sibling;
    tcb->next_sibling = NULL;
    tcb->prev_sibling = NULL;
}

struct as_t *create_as(struct tcb_t *owner)
{
    unsigned as_idx = alloc_as();
    if (as_idx == MAX_ADDRESS_SPACES)
    {
        /* Address-space pool exhausted. Fail cleanly instead of
         * panicking: with the space_control self-service case
         * (kern/syscall/space_control.c) unprivileged pagers can
         * create address spaces, so exhaustion must be a recoverable
         * error, not a kernel panic. */
        return NULL;
    }
    struct as_t *result = &as_pool[as_idx];
    result->first_thread = owner;
    result->utcb_page = L4_nilpage;
    result->ref_count = 1;
    result->mapping_count = 0;
    /* The owner heads the new AS's sibling list; it must not carry
     * stale links from a previous life in another list. */
    if (owner != NULL)
    {
        owner->next_sibling = NULL;
        owner->prev_sibling = NULL;
    }
    return result;
}

void free_as(struct as_t *as)
{
    const unsigned idx = as - as_pool;
    kassert(idx < MAX_ADDRESS_SPACES);
    kassert((as_allocated & (1u << idx)) != 0);
    kassert(as->ref_count == 0);
    /* Provenance sanitization: entries in OTHER address spaces derived
     * from this AS must not keep a pointer to the freed (and
     * reusable) pool slot. Orphaned entries get a NULL mapper and are
     * therefore never cascade-revoked by as_unmap_recursive — a
     * safe-direction under-revocation (documented deviation). */
    for (unsigned i = 0; i < MAX_ADDRESS_SPACES; ++i)
    {
        if (&as_pool[i] == as || !(as_allocated & (1u << i)))
            continue;
        struct as_t *const other = &as_pool[i];
        for (unsigned j = 0; j < other->mapping_count; ++j)
        {
            if (other->mappings[j].mapper_as == as)
                other->mappings[j].mapper_as = NULL;
        }
    }
    as_allocated &= ~(1u << idx);
    as->mapping_count = 0;
    as->first_thread = NULL;
    as->utcb_page = L4_nilpage;
    /* The initial-AS record must not dangle into a reusable pool slot:
     * unlike the former per-AS flag (which lived inside the struct and
     * was reset on reuse), initial_as is a separate pointer. If the
     * root task's AS is ever freed, clear the record so a reallocated
     * slot is not mistaken for the privileged AS; a recreated root AS
     * re-records itself via as_set_initial() in space_control. */
    if (initial_as == as)
        initial_as = NULL;
}

/* --- mapping list operations ------------------------------------------- */

static bool ranges_overlap(unsigned base_a, unsigned size_log2_a,
                           unsigned base_b, unsigned size_log2_b)
{
    const unsigned end_a = base_a + (1u << size_log2_a);
    const unsigned end_b = base_b + (1u << size_log2_b);
    return base_a < end_b && base_b < end_a;
}

static bool range_contains(unsigned outer_base, unsigned outer_size_log2,
                           unsigned inner_base, unsigned inner_size_log2)
{
    return outer_base <= inner_base && inner_base + (1u << inner_size_log2) <=
                                           outer_base + (1u << outer_size_log2);
}

/* Size log2 of the largest power-of-two chunk that starts at `pos`, is
 * naturally aligned, and fits entirely within [pos, end). The
 * alignment bound is the number of trailing zero bits in `pos`; the
 * size bound is floor(log2(end - pos)). */
static unsigned chunk_size_log2(unsigned pos, unsigned end)
{
    unsigned align_log2 = 0;
    while (align_log2 < 31 && (pos & (1u << align_log2)) == 0)
        ++align_log2;
    const unsigned remaining = end - pos;
    unsigned size_log2 = 0;
    while (size_log2 < 31 && (1u << (size_log2 + 1)) <= remaining)
        ++size_log2;
    return (align_log2 < size_log2) ? align_log2 : size_log2;
}

/* Decompose [base, end) into power-of-two aligned chunks and append
 * each as a mapping entry with the given rights and provenance.
 * Returns the number of chunks added, or -1 when the range cannot be
 * represented with valid fpages (chunk smaller than 512 bytes) or the
 * mapping list would overflow (in which case NO entries are added --
 * the caller falls back to whole-entry revocation, a safe-direction
 * over-revocation). */
static int add_range_as_mappings(struct as_t *as, unsigned base, unsigned end,
                                 unsigned rights, struct as_t *mapper_as,
                                 unsigned snd_base)
{
    /* First pass: count chunks and validate representability. */
    unsigned count = 0;
    for (unsigned pos = base; pos < end;)
    {
        const unsigned sl = chunk_size_log2(pos, end);
        if (sl < 9)
            return -1; /* chunk below the 512-byte minimum fpage size */
        ++count;
        pos += 1u << sl;
    }
    if (as->mapping_count + count > AS_MAX_MAPPINGS)
        return -1; /* MPU region budget exhausted */
    /* Second pass: append the chunks. */
    for (unsigned pos = base; pos < end;)
    {
        const unsigned sl = chunk_size_log2(pos, end);
        as->mappings[as->mapping_count++] =
            (struct as_mapping){.base = pos,
                                .size_log2 = sl,
                                .rights = rights,
                                .mapper_as = mapper_as,
                                .snd_base = snd_base};
        pos += 1u << sl;
    }
    return (int)count;
}

int as_map(struct as_t *as, unsigned base, unsigned size_log2, unsigned rights,
           struct as_t *mapper_as, unsigned snd_base)
{
    if (as_is_privileged(as))
        return 0; /* privileged address spaces are not tracked */
    rights &= L4_readable | L4_writable | L4_executable;
    if (rights == 0)
        return 0; /* a mapping without any rights is unobservable */
    /* MPU regions are power-of-two sized (256 B .. 2^31 B here) and
     * naturally aligned; L4 fpages are at least 512 bytes. Reject
     * ranges that would wrap around the 32-bit address space. */
    if (size_log2 < 9 || size_log2 > 31 ||
        (base & ((1u << size_log2) - 1)) != 0 ||
        base + (1u << size_log2) < base)
    {
        return -1;
    }

    for (unsigned i = 0; i < as->mapping_count; ++i)
    {
        struct as_mapping *const m = &as->mappings[i];
        /* The very same mapping already exists (same base, size,
         * mapper AND source address — L4 X.2 §5.2 extension rule):
         * OR the rights (extension, never revocation). */
        if (m->base == base && m->size_log2 == size_log2 &&
            m->mapper_as == mapper_as && m->snd_base == snd_base)
        {
            m->rights |= rights;
            return 0;
        }
        /* Already covered by an existing entry with superset rights:
         * no-op. The covered sub-mapping's provenance is NOT recorded
         * (safe-direction under-revocation on later unmaps). */
        if (range_contains(m->base, m->size_log2, base, size_log2) &&
            (m->rights & rights) == rights)
        {
            return 0;
        }
    }

    /* Drop entries that are contained in the new mapping with subset
     * rights, and implicitly unmap conflicting (overlapping) entries
     * (L4 X.2 §5.2). Note: partial overlaps still drop the whole
     * entry here (the map path), unlike the unmap path which splits.
     * This is a safe-direction approximation: the non-overlapping
     * parts of a partially-overlapped entry are lost on map, but the
     * mapper can always re-map them. */
    for (unsigned i = 0; i < as->mapping_count;)
    {
        struct as_mapping *const m = &as->mappings[i];
        const bool contained =
            range_contains(base, size_log2, m->base, m->size_log2) &&
            (rights & m->rights) == m->rights;
        const bool overlaps =
            ranges_overlap(base, size_log2, m->base, m->size_log2);
        if (contained || overlaps)
        {
            as->mappings[i] = as->mappings[as->mapping_count - 1];
            --as->mapping_count;
        }
        else
        {
            ++i;
        }
    }

    if (as->mapping_count == AS_MAX_MAPPINGS)
        return -1; /* MPU region budget exhausted */
    as->mappings[as->mapping_count++] =
        (struct as_mapping){.base = base,
                            .size_log2 = size_log2,
                            .rights = rights,
                            .mapper_as = mapper_as,
                            .snd_base = snd_base};
    return 0;
}

/* Forward declaration: defined below, after as_find_mapping/as_rights_on. */
static unsigned as_revoke_range_filtered(struct as_t *as, unsigned base,
                                         unsigned size_log2, unsigned revoke,
                                         uint32_t *revoked_mask,
                                         unsigned as_index);

void as_revoke(struct as_t *as, unsigned base, unsigned size_log2,
               unsigned revoke)
{
    (void)as_revoke_range_filtered(as, base, size_log2, revoke, NULL, 0);
}

const struct as_mapping *as_find_mapping(const struct as_t *as, unsigned addr)
{
    if (as == NULL)
        return NULL;
    for (unsigned i = 0; i < as->mapping_count; ++i)
    {
        const struct as_mapping *const m = &as->mappings[i];
        if (addr >= m->base && addr < m->base + (1u << m->size_log2))
        {
            return m;
        }
    }
    return NULL;
}

unsigned as_rights_on(const struct as_t *as, unsigned base, unsigned size_log2)
{
    if (as_is_privileged(as))
        return L4_fully_accessible;
    for (unsigned i = 0; i < as->mapping_count; ++i)
    {
        const struct as_mapping *const m = &as->mappings[i];
        if (range_contains(m->base, m->size_log2, base, size_log2))
            return m->rights;
    }
    return 0;
}

/* Revoke `rights` on the overlap of [base, base+2^size_log2) with
 * mappings in `as` whose mapper_as is in `revoked_mask` (the
 * provenance filter for the recursive cascade). Entries are split on
 * partial overlap into power-of-two chunks (L4 X.2 §4.2, issue #57).
 * When `revoked_mask` is NULL, all entries are processed (the plain
 * as_revoke case). Returns the number of entries modified; when
 * revoked_mask is non-NULL, also sets the AS's own bit in
 * *revoked_mask if any entry was modified (for fixpoint cascade
 * detection). When a split would exceed the MPU region budget
 * (AS_MAX_MAPPINGS) or produce a chunk below the 512-byte minimum
 * fpage size, the entry falls back to whole-entry bit clearing
 * (safe-direction over-revocation). */
static unsigned as_revoke_range_filtered(struct as_t *as, unsigned base,
                                         unsigned size_log2, unsigned revoke,
                                         uint32_t *revoked_mask,
                                         unsigned as_index)
{
    if (as_is_privileged(as))
        return 0;
    revoke &= L4_readable | L4_writable | L4_executable;
    if (revoke == 0)
        return 0;
    const unsigned revoke_end = base + (1u << size_log2);
    unsigned modified = 0;
    for (unsigned i = 0; i < as->mapping_count;)
    {
        struct as_mapping *const m = &as->mappings[i];
        /* Provenance filter: only process entries derived from a
         * revoked source AS. */
        if (revoked_mask != NULL &&
            (m->mapper_as == NULL ||
             !(*revoked_mask & (1u << (unsigned)(m->mapper_as - as_pool)))))
        {
            ++i;
            continue;
        }
        const unsigned m_base = m->base;
        const unsigned m_end = m->base + (1u << m->size_log2);
        if (m_base >= revoke_end || base >= m_end)
        {
            ++i; /* no overlap */
            continue;
        }
        const unsigned ov_lo = (base > m_base) ? base : m_base;
        const unsigned ov_hi = (revoke_end < m_end) ? revoke_end : m_end;
        /* Full containment: clear rights on the whole entry. */
        if (ov_lo == m_base && ov_hi == m_end)
        {
            const unsigned before = m->rights;
            m->rights &= ~revoke;
            if (m->rights == before)
            {
                ++i;
                continue;
            }
            ++modified;
            if (m->rights == 0)
            {
                as->mappings[i] = as->mappings[as->mapping_count - 1];
                --as->mapping_count;
            }
            else
            {
                ++i;
            }
            continue;
        }
        /* Partial overlap: split the entry (same logic as
         * as_revoke_range). */
        const unsigned saved_rights = m->rights;
        const unsigned saved_size_log2 = m->size_log2;
        struct as_t *const saved_mapper = m->mapper_as;
        const unsigned saved_snd_base = m->snd_base;
        const unsigned remaining_rights = saved_rights & ~revoke;
        if (remaining_rights == saved_rights)
        {
            ++i;
            continue;
        }
        as->mappings[i] = as->mappings[as->mapping_count - 1];
        --as->mapping_count;
        ++modified;
        unsigned added = 0;
        int r = 0;
        if (m_base < ov_lo)
            r = add_range_as_mappings(as, m_base, ov_lo, saved_rights,
                                      saved_mapper, saved_snd_base);
        if (r >= 0)
            added += (unsigned)r;
        if (r >= 0 && ov_hi < m_end)
            r = add_range_as_mappings(as, ov_hi, m_end, saved_rights,
                                      saved_mapper, saved_snd_base);
        if (r >= 0)
            added += (unsigned)r;
        if (r >= 0 && remaining_rights != 0)
            r = add_range_as_mappings(as, ov_lo, ov_hi, remaining_rights,
                                      saved_mapper, saved_snd_base);
        if (r >= 0)
            added += (unsigned)r;
        if (r < 0)
        {
            while (added > 0)
            {
                --as->mapping_count;
                --added;
            }
            if (as->mapping_count < AS_MAX_MAPPINGS)
            {
                as->mappings[as->mapping_count++] =
                    (struct as_mapping){.base = m_base,
                                        .size_log2 = saved_size_log2,
                                        .rights = remaining_rights,
                                        .mapper_as = saved_mapper,
                                        .snd_base = saved_snd_base};
            }
        }
    }
    if (modified > 0 && revoked_mask != NULL)
        *revoked_mask |= 1u << as_index;
    return modified;
}

/* Spec-conformant recursive unmap (L4 X.2 §4.2): revoke `rights` on
 * [base, 2^size_log2) in every address space holding a mapping DERIVED
 * from `source`'s mappings, following the mapper_as provenance chain
 * transitively, instead of scanning all address spaces blindly.
 *
 * `source` is the caller's address space. With include_self (control
 * bit f=1) its own overlapping entries are revoked directly; with
 * f=0 the source AS remains completely unchanged (the spec: "remain
 * unchanged in the current address space") and only its mappees are
 * revoked. The cascade is range-limited to the given fpage and runs
 * as a fixpoint over a bitmask of AS pool indices whose mappings
 * were revoked: every pass revokes at least one entry or terminates,
 * so it is bounded by the total entry count (16 ASes x 8 entries).
 * Partial overlaps are handled by splitting entries into power-of-two
 * chunks (issue #57), so revocation is exact within the fpage range.
 *
 * Remaining approximations (documented deviations): orphaned entries
 * (NULL mapper, e.g. after their mapper AS was freed) are never
 * cascade-revoked; provenance of mappings covered by a superset entry
 * is not recorded (see as_map). All are safe-direction (under-
 * revocation), never a blind global scan. */
void as_unmap_recursive(struct as_t *source, unsigned base, unsigned size_log2,
                        unsigned rights, bool include_self)
{
    if (source == NULL)
        return; /* kernel threads never invoke syscalls; defensive */
    uint32_t revoked = 1u << (unsigned)(source - as_pool);
    if (include_self)
        as_revoke(source, base, size_log2, rights);

    bool changed = true;
    while (changed)
    {
        changed = false;
        for (unsigned i = 0; i < MAX_ADDRESS_SPACES; ++i)
        {
            if (!(as_allocated & (1u << i)))
                continue;
            struct as_t *const as = &as_pool[i];
            if (as_is_privileged(as))
                continue; /* untracked */
            if (!include_self && as == source)
                continue; /* f=0: the current AS remains unchanged */
            const unsigned modified = as_revoke_range_filtered(
                as, base, size_log2, rights, &revoked, i);
            if (modified > 0)
                changed = true;
        }
    }
}
