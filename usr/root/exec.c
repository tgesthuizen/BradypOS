#include "exec.h"
#include "memory.h"
#include "variables.h"
#include <l4/ipc.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <l4/time.h>
#include <l4/utcb.h>
#include <libelf.h>
#include <string.h>

struct root_elf_load_state
{
    unsigned char *elf_base;
    unsigned map_count;
    /* Thread id of the program being loaded; every page elf_alloc_rw()
     * allocates is recorded under this owner so it can be reclaimed
     * when the program exits (or the load fails). */
    L4_thread_id owner;
};

static int elf_read_file(size_t offset, size_t size, void *data, void *user)
{
    struct root_elf_load_state *const state = user;
    memcpy(data, state->elf_base + offset, size);
    return 0;
}

static int elf_to_l4_perm(int perm)
{
    return ((perm & LIBELF_ACCESS_R) != 0) * L4_readable |
           ((perm & LIBELF_ACCESS_W) != 0) * L4_writable |
           ((perm & LIBELF_ACCESS_X) != 0) * L4_executable;
}

static int add_mapping(struct root_elf_load_state *state,
                       struct L4_map_item item)
{
    if (1 + state->map_count * 2 + 2 >= L4_MR_COUNT)
    {
        return 1;
    }
    item.c = 1;
    memcpy(&__utcb.mr[1 + state->map_count * 2], &item, sizeof(unsigned) * 2);
    ++state->map_count;
    return 0;
}

/* Smallest power of two >= value, at least 2^min_log2. */
static unsigned pow2_log2_at_least(size_t value, unsigned min_log2)
{
    unsigned log2 = min_log2;
    while (log2 < 31 && ((size_t)1 << log2) < value)
        ++log2;
    return log2;
}

static int elf_alloc_rw(void **location, size_t size, size_t align,
                        size_t align_offset, int perm, void *user)
{
    (void)align;
    struct root_elf_load_state *state = user;
    /* MPU regions are naturally aligned power-of-two blocks: round the
     * allocation up to a power of two and allocate it aligned to its
     * size, so that the whole block maps as exactly one MPU region
     * (docs/mpu-design.md). The segment itself sits at
     * addr + align_offset inside the block. */
    const size_t total = size + align_offset;
    const unsigned log2 = pow2_log2_at_least(total, 9);
    const size_t block_size = (size_t)1 << log2;
    const size_t num_pages = block_size / 512;
    void *const addr = alloc_pages_aligned(num_pages, log2);
    if (addr == NULL)
        return 1;
    /* Record the pages under the program's thread id so they are
     * reclaimed when the program exits (or the load fails); fail the
     * allocation instead of leaking when the tracking table is full. */
    if (mem_record_add(state->owner, addr, num_pages, MEM_RECORD_SEGMENT) != 0)
    {
        free_pages(addr, num_pages);
        return 1;
    }
    const struct L4_map_item map_item =
        L4_map_item(L4_fpage_add_rights(L4_fpage_log2((unsigned)addr, log2),
                                        elf_to_l4_perm(perm)),
                    (unsigned)addr);
    if (add_mapping(state, map_item) != 0)
        return 1;
    *location = (unsigned char *)addr + align_offset;
    return 0;
}

static int elf_map(void **location, size_t offset, size_t size, size_t align,
                   size_t align_offset, int perm, void *user)
{
    (void)align;
    (void)align_offset;
    struct root_elf_load_state *const state = user;
    void *const addr = state->elf_base + offset;
    /* The read-only segment is mapped straight from the romfs flash
     * image. MPU regions are naturally aligned power-of-two blocks, so
     * map the smallest power-of-two window that contains the segment
     * (base aligned down, size rounded up until it fits). The window
     * can over-cover neighboring romfs content read-only -- a
     * documented MVP constraint (docs/mpu-design.md). */
    unsigned log2 = pow2_log2_at_least(size, 9);
    while (log2 < 31 &&
           (((unsigned)addr & ((1u << log2) - 1)) + size > (1u << log2)))
        ++log2;
    if (((unsigned)addr & ((1u << log2) - 1)) + size > (1u << log2))
        return 1; /* cannot be represented as one region */
    const unsigned base = (unsigned)addr & ~((1u << log2) - 1);
    const struct L4_map_item map_item = L4_map_item(
        L4_fpage_add_rights(L4_fpage_log2(base, log2), elf_to_l4_perm(perm)),
        (unsigned)addr);
    if (add_mapping(state, map_item) != 0)
        return 1;
    *location = addr;
    return 0;
}

static const struct libelf_ops elf_ops = {
    .read_elf_file = elf_read_file,
    .alloc_rw = elf_alloc_rw,
    .map = elf_map,
    .symbol = NULL,
};

/* Known device drivers and the MMIO windows each needs mapped into its
 * address space so that the unprivileged driver can reach its hardware
 * (MVP mechanism; a proper L4 IO-fpage protocol is future work).
 *
 * Each window is 16 KiB, not 4 KiB: the rp2040_utils mmio helpers
 * (mmio_set32/mmio_clear32/mmio_xor32/mmio_write_masked32) access the
 * RP2040's atomic register aliases at peripheral_base + 0x1000 (XOR),
 * + 0x2000 (SET) and + 0x3000 (CLR), which lie in the three pages
 * following the peripheral's own page. All bases below are naturally
 * aligned to 16 KiB and each window covers exactly one peripheral plus
 * its aliases -- no neighboring peripheral is granted. The pl011 driver
 * owns UART0 and drives it through the RESETS, IO_BANK0 (GPIO muxing)
 * and PADS_BANK0 (pad controls) peripherals. */
struct driver_mmio
{
    const char *name;
    unsigned base;
    unsigned size_log2;
};

static const struct driver_mmio driver_mmios[] = {
    {"pl011", 0x40034000u, 14}, /* UART0 + atomic aliases, RW + XN */
    {"pl011", 0x4000c000u, 14}, /* RESETS + atomic aliases, RW + XN */
    {"pl011", 0x40014000u, 14}, /* IO_BANK0 + atomic aliases, RW + XN */
    {"pl011", 0x4001c000u, 14}, /* PADS_BANK0 + atomic aliases, RW + XN */
};

static const char *path_basename(const char *path)
{
    const char *base = path;
    for (const char *p = path; *p != '\0'; ++p)
    {
        if (*p == '/')
            base = p + 1;
    }
    return base;
}

/* Send one map item to the (not yet started) child thread. The child
 * is TS_ACTIVE with root as its pager, so the kernel delivers the
 * message through the pager-message path; the child's acceptor
 * (initialized by the kernel's write_utcb) accepts mappings into the
 * complete address space. */
static int send_map_item(L4_thread_id program_id, struct L4_map_item item)
{
    item.c = 0;
    L4_load_map_item(1, &item);
    __utcb.mr[0] = (L4_msg_tag_t){.u = 0, .t = 2, .flags = 0, .label = 1}.raw;
    L4_thread_id from;
    const L4_msg_tag_t answer_tag =
        L4_ipc(program_id, L4_NILTHREAD,
               L4_timeouts(L4_zero_time, L4_zero_time), &from);
    return L4_ipc_failed(answer_tag) ? 1 : 0;
}

/* Load an ELF executable from elf_base, create a new thread/address space
 * for it, map its segments, and start it via the pager start protocol.
 * Returns the new thread's global ID, or L4_NILTHREAD on failure.
 * The new thread's pager and scheduler are set to the root thread.
 * `path` is the program's romfs path, used to select driver-specific
 * MMIO mappings.
 *
 * All pages allocated for the program (RW segment pages via
 * elf_alloc_rw) are recorded under the program's thread id and reclaimed
 * on every failure path below; on success they are reclaimed when the
 * program exits (root.c, ROOT_EXIT_NOTIFY). */
L4_thread_id load_executable(unsigned char *elf_base, const char *path)
{
    const L4_thread_id program_id = L4_global_id(next_thread_no++, 1);
    // Load ELF file
    enum
    {
        MAX_LOADED_SEGMENTS = 4
    };
    static struct libelf_loaded_segment segments[MAX_LOADED_SEGMENTS];
    static struct libelf_state state;
    state = (struct libelf_state){.max_segments = MAX_LOADED_SEGMENTS,
                                  .num_segments = 0,
                                  .segments = segments};

    struct root_elf_load_state root_state = {
        .elf_base = elf_base, .map_count = 0, .owner = program_id};
    if (load_elf_file(&elf_ops, &state, &root_state) != 0)
    {
        mem_reclaim_owner(program_id);
        return L4_NILTHREAD;
    }
    // Get required symbols
    unsigned utcb;
    unsigned sp_value;
    unsigned got;
    if (locate_elf_symbol(&state, "__utcb", &utcb) != 0)
    {
        mem_reclaim_owner(program_id);
        return L4_NILTHREAD;
    }
    if (locate_elf_symbol(&state, "__sp", &sp_value) != 0)
    {
        mem_reclaim_owner(program_id);
        return L4_NILTHREAD;
    }
    if (locate_elf_symbol(&state, "__global_offset_table", &got) != 0)
    {
        mem_reclaim_owner(program_id);
        return L4_NILTHREAD;
    }

    /* Pager start protocol layout (must match the kernel's
     * pager_start_thread() in kern/syscall/ipc.c and the entry points):
     * the thread starts with SP = mr[2]; the kernel writes the exception
     * frame at [mr[2] - 32, mr[2]); the entry point pops {r0, r1} from
     * [mr[2], mr[2] + 8) -- r0 = UTCB address (unused by all in-tree
     * entry points), r1 = GOT base (moved to r9). We therefore place the
     * two protocol words at [mr[2], mr[2] + 8) with mr[2] = &__sp - 2
     * words, i.e. at [&__sp - 8, &__sp) -- directly below &__sp, inside
     * the program's stack area.
     *
     * None of those writes may overlap the program's 512-byte UTCB area
     * [__utcb, __utcb + 512): for binaries whose __sp coincides with
     * __utcb (all newlib programs via lib/newlib-bradypos/data.S, and
     * usr/pl011 / usr/bsh when their .bss lands 512-aligned) a write at
     * [&__sp] would hit the UTCB's first word -- global_id, which
     * L4_my_global_id() reads -- and silently corrupt it (this is what
     * made every newlib program's exit path fail to delete itself: the
     * clobbered global_id made L4_thread_control() target a nonexistent
     * thread, leaving a zombie thread spinning in its exit loop). Fail
     * the spawn cleanly instead of starting a corrupted thread. */
    const unsigned start_sp = sp_value - 2 * sizeof(unsigned);
    const unsigned write_lo = start_sp - 8 * sizeof(unsigned);
    const unsigned write_hi = start_sp + 2 * sizeof(unsigned);
    const unsigned utcb_lo = utcb;
    const unsigned utcb_hi = utcb + 512;
    if (write_lo < utcb_hi && write_hi > utcb_lo)
    {
        mem_reclaim_owner(program_id);
        return L4_NILTHREAD;
    }

    // Create thread
    if (L4_thread_control(program_id, program_id, my_thread_id, my_thread_id,
                          (void *)utcb) == 0)
    {
        mem_reclaim_owner(program_id);
        return L4_NILTHREAD;
    }
    unsigned old_ctrl;
    if (L4_space_control(program_id, 0,
                         L4_fpage_add_rights(
                             L4_fpage_log2((unsigned)the_kip, 10), L4_readable),
                         L4_fpage_add_rights(L4_fpage_log2(utcb, 9),
                                             L4_readable | L4_writable),
                         L4_NILTHREAD, &old_ctrl) == 0)
    {
        L4_thread_control(program_id, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                          (void *)-1);
        mem_reclaim_owner(program_id);
        return L4_NILTHREAD;
    }

    // Map segments of loaded ELF files into created thread.
    // load_executable runs on the root thread, where L4_my_utcb() returns
    // &__utcb (see root.c), so these helpers address the same mr[]
    // registers as the direct __utcb accesses below.
    const int map_item_idx = 1 + root_state.map_count * 2;
    struct L4_map_item item;
    L4_store_map_item(map_item_idx, &item);
    item.c = 0;
    L4_load_map_item(map_item_idx, &item);
    __utcb.mr[0] =
        (L4_msg_tag_t){
            .u = 0, .t = root_state.map_count * 2, .flags = 0, .label = 1}
            .raw;
    L4_thread_id from;
    L4_msg_tag_t answer_tag =
        L4_ipc(program_id, L4_NILTHREAD,
               L4_timeouts(L4_zero_time, L4_zero_time), &from);
    if (L4_ipc_failed(answer_tag))
    {
        L4_thread_control(program_id, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                          (void *)-1);
        mem_reclaim_owner(program_id);
        return L4_NILTHREAD;
    }

    /* Map MMIO pages for known device drivers (before the thread
     * starts, so its regions are complete at the first context
     * switch). */
    const char *const name = path_basename(path);
    for (unsigned i = 0; i < sizeof(driver_mmios) / sizeof(driver_mmios[0]);
         ++i)
    {
        if (strcmp(name, driver_mmios[i].name) != 0)
            continue;
        const struct L4_map_item mmio_item = L4_map_item(
            L4_fpage_add_rights(
                L4_fpage_log2(driver_mmios[i].base, driver_mmios[i].size_log2),
                L4_readable | L4_writable),
            driver_mmios[i].base);
        if (send_map_item(program_id, mmio_item) != 0)
            return L4_NILTHREAD;
    }

    // Pager start protocol, start the thread
    unsigned *const sp = (unsigned *)start_sp;
    sp[0] = utcb;
    sp[1] = got;
    __utcb.mr[0] = (L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = 0}.raw;
    __utcb.mr[1] = state.entry_point;
    __utcb.mr[2] = (unsigned)sp;
    answer_tag = L4_ipc(program_id, L4_NILTHREAD,
                        L4_timeouts(L4_zero_time, L4_zero_time), &from);
    if (L4_ipc_failed(answer_tag))
    {
        L4_thread_control(program_id, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                          (void *)-1);
        mem_reclaim_owner(program_id);
        return L4_NILTHREAD;
    }
    return program_id;
}
