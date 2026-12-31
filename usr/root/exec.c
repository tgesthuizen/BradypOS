#include "exec.h"
#include "config.h"
#include "memory.h"
#include "variables.h"
#include <l4/ipc.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <l4/time.h>
#include <l4/utcb.h>
#include <libelf.h>
#include <stdbool.h>
#include <string.h>

/* ----- privileged-spawn UTCB blocks -------------------------------------
 *
 * A program started via a `privload` inittab line or a ROOT_PRIVLOAD
 * request runs as a thread inside ROOT's own address space -- per L4
 * X.2 p.7 its threads are then privileged, which is what lets trusted
 * test suites invoke ThreadControl/SpaceControl directly. Its UTCB must
 * lie inside root's UTCB area: root's 2048-byte area (usr/root/data.s)
 * holds root (+0), the romfs server (+192) and two privileged-spawn
 * blocks at +384 and +960. Each block reserves three 192-byte slots
 * (stride 192 = 3*64 keeps every slot 64-byte aligned so each UTCB
 * address is a valid local thread ID per L4 X.2 p.14 and passes the
 * kernel's L4_UTCB_ALIGN validation): the main's UTCB plus the +192/+384
 * child slots the test framework derives from the main's relocated UTCB
 * address (ITEST_UTCB_STRIDE, ITEST_MAX_THREADS = 3 in
 * tests/framework/). Two blocks cover the in-tree images (the
 * sequential test driver holds one block for its whole lifetime and
 * runs one suite at a time); a privileged spawn beyond that is refused
 * cleanly. */
#define ROOT_PRIV_BLOCK_OFFSET 384u
#define ROOT_PRIV_BLOCK_STRIDE 576u /* 3 slots * 192 bytes */
#define ROOT_PRIV_BLOCK_COUNT 2

static L4_thread_id priv_block_tid[ROOT_PRIV_BLOCK_COUNT];

/* Find a free privileged-spawn block, or -1 when all are in use. The
 * block is only committed to the table once the thread has started:
 * load_executable runs on root's single thread, so no concurrent
 * allocation can race the scan, and a failed load simply leaves the
 * block free. */
static int priv_block_find_free(void)
{
    for (unsigned i = 0; i < ROOT_PRIV_BLOCK_COUNT; ++i)
        if (priv_block_tid[i] == L4_NILTHREAD)
            return (int)i;
    return -1;
}

/* Release the privileged-spawn block when the privileged main exits
 * (called from root.c on ROOT_EXIT_NOTIFY). */
void root_privileged_slot_release(L4_thread_id tid)
{
    for (unsigned i = 0; i < ROOT_PRIV_BLOCK_COUNT; ++i)
        if (priv_block_tid[i] == tid)
        {
            priv_block_tid[i] = L4_NILTHREAD;
            return;
        }
}

/* True when `tid` is a thread root started via a privload (inittab line
 * or ROOT_PRIVLOAD request) that is still alive. Root honors
 * ROOT_PRIVLOAD requests only from such requesters: privilege
 * delegations flow from the inittab's privload lines as a capability. */
bool root_thread_is_privileged(L4_thread_id tid)
{
    for (unsigned i = 0; i < ROOT_PRIV_BLOCK_COUNT; ++i)
        if (priv_block_tid[i] == tid)
            return true;
    return false;
}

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
 * and PADS_BANK0 (pad controls) peripherals. The spi driver owns SPI0
 * and drives it through the same RESETS, IO_BANK0 (GPIO muxing) and
 * PADS_BANK0 (pad controls) peripherals. The sdcard driver needs no
 * MMIO windows: it reaches the SD card through the spi driver over
 * IPC. */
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
    {"spi", 0x4003c000u, 14},   /* SPI0 + atomic aliases, RW + XN */
    {"spi", 0x4000c000u, 14},   /* RESETS + atomic aliases, RW + XN */
    {"spi", 0x40014000u, 14},   /* IO_BANK0 (GPIO) + atomic aliases, RW + XN */
    {"spi", 0x4001c000u, 14},   /* PADS_BANK0 + atomic aliases, RW + XN */
};

const char *path_basename(const char *path)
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
 * When `privileged` is set (privload inittab line or ROOT_PRIVLOAD
 * request), the thread is created inside ROOT's own address space instead of
 * a fresh one: per L4 X.2 p.7 it is then a privileged thread. No
 * space_control and no map items are needed -- map/grant items to a
 * privileged receiver are spec no-ops and the MPU background region (or
 * full access without an MPU) covers the loaded image. The thread's UTCB
 * is the main slot of a free privileged-spawn block in root's UTCB area,
 * passed to the program as the r0 word of
 * the pager start protocol.
 *
 * All pages allocated for the program (RW segment pages via
 * elf_alloc_rw) are recorded under the program's thread id and reclaimed
 * on every failure path below; on success they are reclaimed when the
 * program exits (root.c, ROOT_EXIT_NOTIFY). */
L4_thread_id load_executable(unsigned char *elf_base, const char *path,
                             bool privileged)
{
    int priv_block = -1;
    if (privileged)
    {
        priv_block = priv_block_find_free();
        if (priv_block < 0)
            return L4_NILTHREAD;
    }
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

    /* Privileged spawns run inside root's own address space, so their
     * UTCB must lie inside root's UTCB area: use the main slot of the
     * free privileged-spawn block (root at +0, romfs server at +192;
     * block layout above). The address is handed to the program as the
     * r0 word of the pager start protocol below. */
    if (privileged)
        utcb = (unsigned)&__utcb + ROOT_PRIV_BLOCK_OFFSET +
               (unsigned)priv_block * ROOT_PRIV_BLOCK_STRIDE;

    /* UTCB area fpage size for the new address space: multi-slot
     * binaries (the test framework) declare a 1024-byte aligned __utcb
     * area (tests/framework/data.s .align 10, which also raises the rw
     * PT_LOAD p_align so the runtime address keeps the alignment);
     * single-UTCB binaries are 512-aligned. Derive the fpage log2 from
     * the runtime address -- both sizes contain a slot-0 UTCB, and the
     * larger one is required for the framework's child slots at
     * +192/+384 (ITEST_UTCB_STRIDE). */
    const unsigned utcb_area_log2 = ((utcb & 0x3FFu) == 0) ? 10 : 9;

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
     * None of those writes may overlap the program's UTCB area
     * [__utcb, __utcb + 512) -- the lower 512 bytes, which contain the
     * main thread's slot-0 UTCB of every in-tree binary (child slots of
     * the test framework live at +192/+384 and are started by the
     * framework itself, not through load_executable): for binaries
     * whose __sp coincides with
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
    if (privileged)
    {
        /* Join root's own address space (space specifier = root). The
         * create path does not initialize the UTCB, so re-invoke
         * thread-control on the now-existing thread: the modify path
         * calls write_utcb() and fills in global_id, pager, ... (same
         * two-step as the test framework's spawn). */
        if (L4_thread_control(program_id, my_thread_id, my_thread_id,
                              my_thread_id, (void *)utcb) == 0 ||
            L4_thread_control(program_id, my_thread_id, my_thread_id,
                              my_thread_id, (void *)utcb) == 0)
        {
            mem_reclaim_owner(program_id);
            return L4_NILTHREAD;
        }
    }
    else if (L4_thread_control(program_id, program_id, my_thread_id,
                               my_thread_id, (void *)utcb) == 0)
    {
        mem_reclaim_owner(program_id);
        return L4_NILTHREAD;
    }
    unsigned old_ctrl;
    if (!privileged &&
        L4_space_control(
            program_id, 0,
            L4_fpage_add_rights(L4_fpage_log2((unsigned)the_kip, 10),
                                L4_readable),
            L4_fpage_add_rights(L4_fpage_log2(utcb, utcb_area_log2),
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
    L4_thread_id from;
    L4_msg_tag_t answer_tag;
    if (!privileged)
    {
        const int map_item_idx = 1 + root_state.map_count * 2;
        struct L4_map_item item;
        L4_store_map_item(map_item_idx, &item);
        item.c = 0;
        L4_load_map_item(map_item_idx, &item);
        __utcb.mr[0] =
            (L4_msg_tag_t){
                .u = 0, .t = root_state.map_count * 2, .flags = 0, .label = 1}
                .raw;
        answer_tag = L4_ipc(program_id, L4_NILTHREAD,
                            L4_timeouts(L4_zero_time, L4_zero_time), &from);
        if (L4_ipc_failed(answer_tag))
        {
            L4_thread_control(program_id, L4_NILTHREAD, L4_NILTHREAD,
                              L4_NILTHREAD, (void *)-1);
            mem_reclaim_owner(program_id);
            return L4_NILTHREAD;
        }
    }

    /* Map MMIO pages for known device drivers (before the thread
     * starts, so its regions are complete at the first context
     * switch). Privileged spawns need no MMIO windows: their address
     * space is root's, which keeps full hardware access via the MPU
     * background region. */
    if (!privileged)
    {
        const char *const name = path_basename(path);
        for (unsigned i = 0; i < sizeof(driver_mmios) / sizeof(driver_mmios[0]);
             ++i)
        {
            if (strcmp(name, driver_mmios[i].name) != 0)
                continue;
            const struct L4_map_item mmio_item = L4_map_item(
                L4_fpage_add_rights(L4_fpage_log2(driver_mmios[i].base,
                                                  driver_mmios[i].size_log2),
                                    L4_readable | L4_writable),
                driver_mmios[i].base);
            if (send_map_item(program_id, mmio_item) != 0)
                return L4_NILTHREAD;
        }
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
    if (privileged)
        priv_block_tid[priv_block] = program_id;
    return program_id;
}
