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

static int elf_alloc_rw(void **location, size_t size, size_t align,
                        size_t align_offset, int perm, void *user)
{
    (void)align;
    (void)align_offset;
    (void)perm;
    struct root_elf_load_state *state = user;
    const size_t actual_size = size + align_offset;
    const size_t num_pages =
        actual_size / 512 + ((actual_size & (512 - 1)) != 0);
    void *const addr = alloc_pages(num_pages);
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
        L4_map_item(L4_fpage_add_rights(L4_fpage((unsigned)addr, size),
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
    const struct L4_map_item map_item =
        L4_map_item(L4_fpage_add_rights(L4_fpage((unsigned)addr, size),
                                        elf_to_l4_perm(perm)),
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

/* Load an ELF executable from elf_base, create a new thread/address space
 * for it, map its segments, and start it via the pager start protocol.
 * Returns the new thread's global ID, or L4_NILTHREAD on failure.
 * The new thread's pager and scheduler are set to the root thread.
 *
 * All pages allocated for the program (RW segment pages via
 * elf_alloc_rw) are recorded under the program's thread id and reclaimed
 * on every failure path below; on success they are reclaimed when the
 * program exits (root.c, ROOT_EXIT_NOTIFY). */
L4_thread_id load_executable(unsigned char *elf_base)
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
