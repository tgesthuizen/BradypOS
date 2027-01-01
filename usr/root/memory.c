#include "memory.h"
#include "variables.h"
#include <errno.h>
#include <l4/bootinfo.h>
#include <l4/fpage.h>
#include <l4/ipc.h>
#include <l4/kip.h>
#include <l4/space.h>
#include <linked_list_alloc.h>
#include <root.h>
#include <stddef.h>

// The RAM segment of the executable ends after BSS
extern unsigned char __bss_end;

enum
{
    RPI_PICO_SRAM_BASE = 0x20000000,
    /* Main SRAM is 256 KiB (0x20000000-0x20040000); SCRATCH_X and SCRATCH_Y
     * are separate 4 KiB banks above it. The heap excludes the scratch banks
     * because the kernel stack lives at 0x20040000 (see kern/start.s) and
     * must never be handed out via ROOT_ALLOC_MEM. */
    RPI_PICO_SRAM_SIZE = 0x00040000,
    RPI_PICO_SRAM_END = RPI_PICO_SRAM_BASE + RPI_PICO_SRAM_SIZE,
};

static struct linked_list_alloc_state state;

/* ----- per-thread page ownership tracking (see memory.h) ----------------
 *
 * Static table: root has no malloc. 64 records x 12 bytes = 768 bytes of
 * .bss. The worst in-tree case is a handful of concurrently alive
 * load_executable() children (thread budget <= 16 total threads) with
 * one RW segment record each plus up to 8 outstanding malloc-region
 * grants per newlib child, so 64 records is ample; when the table is
 * full the allocation fails cleanly instead of leaking. */
enum
{
    MEM_MAX_RECORDS = 64,
};

struct mem_record
{
    L4_thread_id owner;
    unsigned base;
    unsigned short num_pages;
    unsigned char kind;
    unsigned char used;
};

static struct mem_record mem_records[MEM_MAX_RECORDS];

int mem_record_add(L4_thread_id owner, void *base, size_t num_pages,
                   enum mem_record_kind kind)
{
    for (unsigned i = 0; i < MEM_MAX_RECORDS; ++i)
    {
        if (mem_records[i].used)
            continue;
        mem_records[i] = (struct mem_record){
            .owner = owner,
            .base = (unsigned)base,
            .num_pages = (unsigned short)num_pages,
            .kind = (unsigned char)kind,
            .used = 1,
        };
        return 0;
    }
    return -1;
}

int mem_record_remove(L4_thread_id owner, void *base, size_t num_pages,
                      enum mem_record_kind kind)
{
    for (unsigned i = 0; i < MEM_MAX_RECORDS; ++i)
    {
        if (!mem_records[i].used || mem_records[i].owner != owner ||
            mem_records[i].kind != (unsigned char)kind ||
            mem_records[i].base != (unsigned)base ||
            mem_records[i].num_pages != (unsigned short)num_pages)
            continue;
        mem_records[i].used = 0;
        return 1;
    }
    return 0;
}

unsigned mem_reclaim_owner(L4_thread_id owner)
{
    unsigned freed = 0;
    for (unsigned i = 0; i < MEM_MAX_RECORDS; ++i)
    {
        if (!mem_records[i].used || mem_records[i].owner != owner)
            continue;
        free_pages((void *)mem_records[i].base, mem_records[i].num_pages);
        freed += mem_records[i].num_pages;
        mem_records[i].used = 0;
    }
    return freed;
}

static unsigned align_to_page(unsigned value)
{
    const unsigned align_mask = LINKED_LIST_ALLOC_PAGE_SIZE - 1;
    return (value + align_mask) & ~align_mask;
}

static unsigned find_heap_start()
{
    struct L4_boot_info_header *const header =
        L4_read_kip_ptr(the_kip, the_kip->boot_info);
    const unsigned num_entries = L4_boot_info_entries(header);
    L4_boot_info_rec_t *current_entry = L4_boot_info_first_entry(header);
    unsigned highest_bss_address = 0;
    for (unsigned i = 0; i < num_entries;
         ++i, current_entry = L4_boot_rec_next(current_entry))
    {
        if (L4_boot_rec_type(current_entry) != L4_BOOT_INFO_EXE)
        {
            continue;
        }
        struct L4_boot_info_record_exe *const exe =
            (struct L4_boot_info_record_exe *)current_entry;
        const unsigned max_address_data = exe->data.vstart + exe->data.size;
        if (max_address_data > highest_bss_address)
            highest_bss_address = max_address_data;
        const unsigned max_address_bss = exe->bss.vstart + exe->bss.size;
        if (max_address_bss > highest_bss_address)
            highest_bss_address = max_address_bss;
    }
    return align_to_page(highest_bss_address);
}

void init_memory_management()
{
    const unsigned heap_base_aligned = find_heap_start();
    const unsigned num_pages = (RPI_PICO_SRAM_END - heap_base_aligned) >>
                               LINKED_LIST_ALLOC_PAGE_SIZE_LOG2;
    init_linked_list_alloc_state(&state, (unsigned char *)heap_base_aligned,
                                 num_pages);
}

/* Pages currently handed out via alloc_pages()/alloc_pages_aligned()
 * and not yet returned through free_pages(). Every hand-out and return
 * funnels through these three wrappers (load_executable() RW segments,
 * ROOT_ALLOC_MEM grants, mem_reclaim_owner()), so the counter stays
 * exact. Reported to userspace via ROOT_STATS (see stats.c). */
static size_t heap_pages_allocated;

void *alloc_pages(size_t num_pages)
{
    void *const mem = linked_list_alloc_pages(&state, num_pages);
    if (mem != NULL)
        heap_pages_allocated += num_pages;
    return mem;
}

void *alloc_pages_aligned(size_t num_pages, unsigned align_log2)
{
    void *const mem =
        linked_list_alloc_pages_aligned(&state, num_pages, align_log2);
    if (mem != NULL)
        heap_pages_allocated += num_pages;
    return mem;
}
void free_pages(void *base, size_t num_pages)
{
    if (heap_pages_allocated >= num_pages)
        heap_pages_allocated -= num_pages;
    else
        heap_pages_allocated = 0;
    return linked_list_free_pages(&state, base, num_pages);
}

/* Heap usage in 512-byte pages, for the ROOT_STATS reply. */
void mem_stats(unsigned *used_pages, unsigned *total_pages)
{
    *used_pages = (unsigned)heap_pages_allocated;
    *total_pages = (unsigned)state.page_count;
}

static void create_ipc_alloc_error(int errno)
{
    L4_msg_tag_t tag;
    tag.flags = 0;
    tag.label = ROOT_ERROR;
    tag.u = 1;
    tag.t = 0;
    L4_load_mr(0, tag.raw);
    L4_load_mr(1, errno);
}

/**
 * ROOT_ALLOC_MEM handler: allocates the requested fpage (power-of-two
 * size, naturally aligned so it forms a valid MPU region) from the
 * root heap and replies with a grant item (L4 X.2 §5.3, p. 57; the
 * two-word grant item sits at MR 1..2, so the tag declares u = 0,
 * t = 2). The kernel applies the grant side effect on delivery:
 * the fpage is mapped into the caller's address space with the
 * requested rights (AND the granter's rights).
 *
 * The reply is spec-conformant (L4 X.2, "Messages and Message
 * Registers", p. 51): the untyped words live in MR 1..u and the typed
 * items in MR u+1..u+t.
 */
void handle_ipc_alloc(L4_msg_tag_t msg_tag, L4_thread_id from)
{
    if (msg_tag.u != 2 || msg_tag.t != 0)
    {
        create_ipc_alloc_error(EINVAL);
        return;
    }
    L4_fpage_t requested_fpage;
    L4_store_mr(1, &requested_fpage.raw);
    /* Sanity-check the requested size before shifting by it: s encodes
     * log2(size) - 9, and anything above 9 (> 256 KiB, larger than the
     * entire main SRAM heap) can never be satisfied anyway. This also
     * keeps the shift below well-defined. */
    if (requested_fpage.s > 9)
    {
        create_ipc_alloc_error(EINVAL);
        return;
    }
    // The requested fpage encodes the size as 1 << (s + 9) bytes;
    // alloc_pages_aligned takes a count of 512-byte pages and the
    // log2 byte alignment. The allocation is naturally aligned to its
    // (power-of-two) size so that the granted fpage forms a valid MPU
    // region.
    const size_t num_pages = (size_t)1 << requested_fpage.s;
    void *mem = alloc_pages_aligned(num_pages, requested_fpage.s + 9);
    if (mem == NULL)
    {
        create_ipc_alloc_error(ENOMEM);
        return;
    }
    /* Track the grant so the pages can be reclaimed when the owner
     * exits; fail the allocation (instead of leaking) when the tracking
     * table is full. */
    if (mem_record_add(from, mem, num_pages, MEM_RECORD_GRANT) != 0)
    {
        free_pages(mem, num_pages);
        create_ipc_alloc_error(ENOMEM);
        return;
    }
    L4_fpage_t allocated_fpage =
        L4_fpage_add_rights(L4_fpage_log2((unsigned)mem, requested_fpage.s + 9),
                            L4_rights(requested_fpage));
    struct L4_grant_item grant_item = L4_grant_item(allocated_fpage, 0);
    L4_msg_tag_t answer_tag;
    answer_tag.flags = 0;
    answer_tag.label = ROOT_ALLOC_MEM_RET;
    answer_tag.u = 0;
    answer_tag.t = 2;
    L4_load_mr(0, answer_tag.raw);
    L4_load_grant_item(1, &grant_item);
}

void handle_ipc_free(L4_msg_tag_t msg_tag, L4_thread_id from)
{
    if (msg_tag.u != 2 || msg_tag.t != 0)
    {
        create_ipc_alloc_error(EINVAL);
        return;
    }
    L4_fpage_t target_page;
    L4_store_mr(1, &target_page.raw);
    if (target_page.s > 9)
    {
        create_ipc_alloc_error(EINVAL);
        return;
    }
    /* Only honor frees that match an outstanding grant record of the
     * caller: this rejects double frees and frees of pages that were
     * never granted to this thread (both would corrupt the page
     * allocator's free list), and it drops the ownership record so the
     * pages are not reclaimed twice at exit. */
    const size_t num_pages = L4_size(target_page) / (1 << 9);
    if (mem_record_remove(from, (void *)L4_address(target_page), num_pages,
                          MEM_RECORD_GRANT) == 0)
    {
        create_ipc_alloc_error(EINVAL);
        return;
    }
    L4_load_mr(0, target_page.raw);
    L4_unmap((L4_unmap_control_t){.f = 1, .k = 0, .reserved = 0}.raw);
    free_pages((void *)L4_address(target_page), num_pages);
    L4_msg_tag_t answer_tag;
    answer_tag.flags = 0;
    answer_tag.label = ROOT_FREE_MEM_RET;
    answer_tag.u = 0;
    answer_tag.t = 0;
    L4_load_mr(0, answer_tag.raw);
}
