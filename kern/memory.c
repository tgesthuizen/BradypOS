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
     * (L4 X.2 §5.2). Partial overlaps revoke the whole entry --
     * documented approximation. */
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

void as_revoke(struct as_t *as, unsigned base, unsigned size_log2,
               unsigned revoke)
{
    if (as_is_privileged(as))
        return;
    revoke &= L4_readable | L4_writable | L4_executable;
    for (unsigned i = 0; i < as->mapping_count;)
    {
        struct as_mapping *const m = &as->mappings[i];
        if (!ranges_overlap(base, size_log2, m->base, m->size_log2))
        {
            ++i;
            continue;
        }
        m->rights &= ~revoke;
        if (m->rights == 0)
        {
            as->mappings[i] = as->mappings[as->mapping_count - 1];
            --as->mapping_count;
        }
        else
        {
            ++i;
        }
    }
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

/* Revoke `rights` on a single mapping entry. Returns 0 when nothing
 * changed, 1 when rights bits were cleared (entry stays), 2 when the
 * entry was removed (swap-with-last: a new entry now occupies slot j). */
static unsigned revoke_entry(struct as_t *as, unsigned j, unsigned rights)
{
    struct as_mapping *const m = &as->mappings[j];
    const unsigned before = m->rights;
    m->rights &= ~rights;
    if (m->rights == before)
        return 0;
    if (m->rights == 0)
    {
        as->mappings[j] = as->mappings[as->mapping_count - 1];
        --as->mapping_count;
        return 2;
    }
    return 1;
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
 * revoked. The cascade is range-limited to the given fpage (plus
 * whole-entry spillover from the partial-overlap approximation) and
 * runs as a fixpoint over a bitmask of AS pool indices whose mappings
 * were revoked: every pass revokes at least one entry or terminates,
 * so it is bounded by the total entry count (16 ASes x 8 entries).
 *
 * Approximations (documented deviations): orphaned entries (NULL
 * mapper, e.g. after their mapper AS was freed) are never cascade-
 * revoked; provenance of mappings covered by a superset entry is not
 * recorded (see as_map); revocation within the fpage range may hit a
 * derived entry whose own source entry lay outside it. All are
 * safe-direction (under- or range-limited over-revocation within the
 * requested fpage), never a blind global scan. */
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
            unsigned j = 0;
            while (j < as->mapping_count)
            {
                struct as_mapping *const m = &as->mappings[j];
                if (m->mapper_as == NULL ||
                    !(revoked & (1u << (unsigned)(m->mapper_as - as_pool))) ||
                    !ranges_overlap(base, size_log2, m->base, m->size_log2))
                {
                    ++j;
                    continue;
                }
                /* Derived from a revoked source within the fpage
                 * range: revoke (whole-entry bit clearing, consistent
                 * with as_revoke's partial-overlap approximation). */
                const unsigned r = revoke_entry(as, j, rights);
                if (r == 0)
                {
                    ++j;
                    continue;
                }
                revoked |= 1u << i;
                changed = true;
                /* r == 2 removed the entry and swapped a new one into
                 * slot j — re-examine it; r == 1 cleared bits only, so
                 * move on (re-examining would find nothing to clear and
                 * the fixpoint must terminate). */
                if (r == 1)
                    ++j;
            }
        }
    }
}
