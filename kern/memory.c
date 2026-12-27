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
    result->privileged = false;
    result->mapping_count = 0;
    return result;
}

void free_as(struct as_t *as)
{
    const unsigned idx = as - as_pool;
    kassert(idx < MAX_ADDRESS_SPACES);
    kassert(as_allocated & (1u << idx));
    as_allocated &= ~(1u << idx);
    as->mapping_count = 0;
    as->ref_count = 0;
    as->first_thread = NULL;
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

int as_map(struct as_t *as, unsigned base, unsigned size_log2, unsigned rights)
{
    if (as == NULL || as->privileged)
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
        /* The very same mapping already exists: extend rights by OR
         * (L4 X.2 §5.2: rights are never revoked by mapping). */
        if (m->base == base && m->size_log2 == size_log2)
        {
            m->rights |= rights;
            return 0;
        }
        /* Already covered by an existing entry with superset rights. */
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
    as->mappings[as->mapping_count++] = (struct as_mapping){
        .base = base, .size_log2 = size_log2, .rights = rights};
    return 0;
}

void as_revoke(struct as_t *as, unsigned base, unsigned size_log2,
               unsigned revoke)
{
    if (as == NULL || as->privileged)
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
    if (as == NULL || as->privileged)
        return L4_fully_accessible;
    for (unsigned i = 0; i < as->mapping_count; ++i)
    {
        const struct as_mapping *const m = &as->mappings[i];
        if (range_contains(m->base, m->size_log2, base, size_log2))
            return m->rights;
    }
    return 0;
}

/* Revoke rights on [base, 2^size_log2) in every allocated address
 * space except `skip` (NULL skips none). Used by the unmap syscall,
 * which approximates L4 X.2 §4.2 recursive unmapping by scanning all
 * address spaces (mapping provenance is not tracked). */
void as_revoke_all(unsigned base, unsigned size_log2, unsigned revoke,
                   const struct as_t *skip)
{
    for (unsigned i = 0; i < MAX_ADDRESS_SPACES; ++i)
    {
        if (!(as_allocated & (1u << i)))
            continue;
        if (&as_pool[i] == skip)
            continue;
        as_revoke(&as_pool[i], base, size_log2, revoke);
    }
}
