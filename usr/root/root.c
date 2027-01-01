#include "clocks.h"
#include "config.h"
#include "exec.h"
#include "memory.h"
#include "spawn.h"
#include "stats.h"
#include "variables.h"
#include <errno.h>
#include <l4/ipc.h>
#include <l4/kip.h>
#include <l4/schedule.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <root.h>
#include <root/service.h>
#include <service.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

register void *__got_location asm("r9");

L4_kip_t *the_kip;
static L4_clock_t starting_time;
L4_thread_id my_thread_id;
L4_thread_id romfs_thread_id;
struct L4_utcb_t *romfs_server_utcb;
unsigned next_thread_no;

// This is our method of indicating a failure in the root thread startup.
// We can't do much, but killing the root thread will make the kernel panic.
void kill_root_thread()
{
    while (1)
        L4_thread_control(my_thread_id, L4_NILTHREAD, L4_NILTHREAD,
                          L4_NILTHREAD, (void *)(unsigned)-1);
}

enum
{
    /* UTCB slot stride within root's 2048-byte area (usr/root/data.s):
     * 192 = 3*64 keeps every slot 64-byte aligned, so each slot address
     * is a valid local thread ID (L4 X.2 p.14: low 6 bits 0) and passes
     * the kernel's L4_UTCB_ALIGN validation. Slots: root +0, romfs
     * server +UTCB_ALIGN, privileged-spawn blocks at +384/+960
     * (usr/root/exec.c). */
    UTCB_ALIGN = 192,
    /* The romfs server handlers keep one or two struct romfs_file_info
     * (ROMFS_NAME_MAX + fields each) on their stack plus libromfs' own
     * locals; 512 bytes overflowed and corrupted adjacent .bss once the
     * name buffer grew from 16 to ROMFS_NAME_MAX bytes. */
    ROMFS_SERVER_STACK_SIZE = 1024,
};
static unsigned char romfs_server_stack[ROMFS_SERVER_STACK_SIZE]
    __attribute__((aligned(16)));

L4_utcb_t *L4_my_utcb()
{
    register unsigned char *const sp asm("sp");
    // Identify root / romfs thread via the stack pointer
    const bool is_romfs_thread =
        (sp > &*romfs_server_stack) &&
        (sp <= (&*romfs_server_stack + ROMFS_SERVER_STACK_SIZE));
    return (L4_utcb_t *)((unsigned char *)&__utcb +
                         is_romfs_thread * UTCB_ALIGN);
}

/* --- pagefault handling (L4 X.2 §7.3, p. 82) ----------------------------
 * Root is the pager of every program it spawns, so the kernel generates
 * pagefault IPCs to root when a program faults. Default policy: record
 * the fault and delete the faulting thread (faults are fatal); no reply
 * is sent. A pager could instead reply with a map/grant item (u=0, t=2)
 * to resolve the fault and resume the thread. */
static struct
{
    L4_thread_id thread;
    unsigned address;
    unsigned ip;
    unsigned reason;
    unsigned count;
} last_pagefault;

static void handle_pagefault(L4_msg_tag_t msg_tag, L4_thread_id from)
{
    unsigned address = 0;
    unsigned ip = 0;
    if (msg_tag.u >= 1)
        L4_store_mr(1, &address);
    if (msg_tag.u >= 2)
        L4_store_mr(2, &ip);
    last_pagefault.thread = from;
    last_pagefault.address = address;
    last_pagefault.ip = ip;
    last_pagefault.reason = L4_PAGEFAULT_REASON(msg_tag);
    ++last_pagefault.count;
    /* Delete the faulting thread; no reply is sent. */
    L4_thread_control(from, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                      (void *)-1);
}

int main()
{

    the_kip = L4_kernel_interface(NULL, NULL, NULL);
    unsigned old_ctrl;
    my_thread_id = L4_global_id(L4_USER_THREAD_START, 1);

    starting_time = L4_system_clock();
    init_memory_management();

    register_service_from_name(my_thread_id, "mem\0");
    register_service_from_name(my_thread_id, "serv");
    // The kernel has cheated a bit when it created us.
    // Add the necessary pages and address space information now in the
    // aftermath. The UTCB area is 2048 bytes when &__utcb is runtime
    // 2048-aligned (guaranteed: usr/root/data.s .align 11 raises the rw
    // PT_LOAD p_align, and the boot loader preserves vaddr mod p_align);
    // derive the fpage size from the runtime address so a layout
    // regression degrades to a clean containment failure at the first
    // privileged spawn instead of silent corruption.
    const unsigned root_utcb_addr = (unsigned)L4_my_utcb();
    unsigned root_utcb_area_log2 = 9;
    if ((root_utcb_addr & 0x3FFu) == 0)
        root_utcb_area_log2 = 10;
    if ((root_utcb_addr & 0x7FFu) == 0)
        root_utcb_area_log2 = 11;
    if (L4_space_control(
            my_thread_id, 0,
            L4_fpage_add_rights(L4_fpage_log2((unsigned)the_kip, 10),
                                L4_readable),
            L4_fpage_add_rights(
                L4_fpage_log2((unsigned)L4_my_utcb(), root_utcb_area_log2),
                L4_readable | L4_writable),
            L4_NILTHREAD, &old_ctrl) != 1)
    {
        kill_root_thread();
    }

    setup_clocks();

    romfs_thread_id = L4_global_id(L4_USER_THREAD_START + 1, 1);
    romfs_server_utcb =
        (struct L4_utcb_t *)((unsigned char *)L4_my_utcb() + UTCB_ALIGN);
    if (L4_thread_control(romfs_thread_id, my_thread_id, my_thread_id,
                          my_thread_id,
                          (unsigned char *)L4_my_utcb() + UTCB_ALIGN) != 1)
    {
        kill_root_thread();
    }
    if (L4_set_priority(romfs_thread_id, 60) == L4_tstate_error)
    {
        kill_root_thread();
    }

    unsigned *romfs_sp =
        (unsigned *)(romfs_server_stack + ROMFS_SERVER_STACK_SIZE);
    *--romfs_sp = (unsigned)__got_location;
    *--romfs_sp = (unsigned)romfs_server_utcb;

    extern void romfs_start();
    L4_set_msg_tag((L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = 0});
    L4_load_mr(1, (unsigned)&romfs_start);
    L4_load_mr(2, (unsigned)romfs_sp);
    L4_thread_id real_from;
    const L4_msg_tag_t answer_tag =
        L4_ipc(romfs_thread_id, L4_NILTHREAD, 0, &real_from);
    if (L4_ipc_failed(answer_tag))
    {
        kill_root_thread();
    }
    register_service_from_name(romfs_thread_id, "rom\0");

    next_thread_no = L4_USER_THREAD_START + 2;

    init_spawn_tracking();
    parse_init_config(romfs_thread_id);

    // Handle IPC requests
    while (1)
    {
        L4_thread_id from;
        const L4_msg_tag_t msg_tag = L4_ipc(
            L4_NILTHREAD, L4_ANYTHREAD, L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(msg_tag))
        {
            // TODO: Properly log error
            continue;
        }

        /* L4 X.2 p.66: a sender executing in our own address space is
         * reported by its LOCAL thread id (its UTCB address), not its
         * global id. Normalize to the global id -- read from the
         * sender's UTCB, reachable because it shares our address space;
         * same pattern as handle_service_register() -- so all bookkeeping
         * below (reply targets, spawn-table requesters, pagefault
         * handling, the privileged-slot tid) works with global ids. */
        if (from != L4_NILTHREAD && L4_is_local_id(from))
            from = L4_global_id_of(from);

        if (L4_is_pagefault_tag(msg_tag))
        {
            handle_pagefault(msg_tag, from);
            continue;
        }

        L4_thread_id reply_to = from;
        bool send_reply = true;
        bool reply_blocking = false;

        switch (msg_tag.label)
        {
        case ROOT_ALLOC_MEM:
            handle_ipc_alloc(msg_tag, from);
            break;
        case ROOT_FREE_MEM:
            handle_ipc_free(msg_tag, from);
            break;
        case ROOT_SPAWN:
            handle_ipc_spawn(msg_tag, from, false);
            break;
        case ROOT_PRIVLOAD:
            handle_ipc_spawn(msg_tag, from, true);
            break;
        case ROOT_THREAD_CREATE:
            handle_ipc_thread_create(msg_tag, from);
            break;
        case ROOT_THREAD_DELETE:
            handle_ipc_thread_delete(msg_tag, from);
            break;
        case ROOT_STATS:
            handle_ipc_stats(msg_tag, from);
            break;
        case ROOT_EXIT_NOTIFY:
        {
            unsigned exit_code;
            L4_thread_id requester =
                handle_ipc_exit_notify(msg_tag, from, &exit_code);
            /* Reclaim the exiting thread: delete it (it parks forever
             * after its EXIT_NOTIFY send, so the delete cannot race with
             * its execution; the delete fails cleanly if the thread
             * already deleted itself) and return all pages root handed
             * out for it -- its load_executable() RW segments and its
             * outstanding ROOT_ALLOC_MEM grants -- to the page
             * allocator. Previously both leaked until the SRAM heap was
             * exhausted. Never delete ourselves. */
            if (from != my_thread_id)
            {
                L4_thread_control(from, L4_NILTHREAD, L4_NILTHREAD,
                                  L4_NILTHREAD, (void *)-1);
                mem_reclaim_owner(from);
                /* A privileged main (spawned inside root's own address
                 * space via a privload) frees its UTCB-area block for
                 * the next privileged spawn. */
                root_privileged_slot_release(from);
            }
            if (requester != L4_NILTHREAD)
            {
                /* Forward exit code to the original spawn requester
                 * instead of replying to the (now dead) child. */
                reply_to = requester;
                /* The forward MUST be delivered: a non-blocking send
                 * could silently fail if the requester is momentarily
                 * not receiving, losing the exit code and hanging the
                 * requester (e.g. the sequential test driver) forever. */
                reply_blocking = true;
                L4_msg_tag_t fwd = {
                    .u = 1, .t = 0, .flags = 0, .label = ROOT_EXIT_NOTIFY};
                L4_load_mr(0, fwd.raw);
                L4_load_mr(1, exit_code);
            }
            else
            {
                /* No requester tracked; don't reply to the dead child. */
                send_reply = false;
            }
            break;
        }
        case SERV_GET:
            handle_service_get(msg_tag, from);
            break;
        case SERV_REGISTER:
            handle_service_register(msg_tag, from);
            break;
        default:
            make_service_ipc_error(EINVAL);
            break;
        }
        if (send_reply)
        {
            const unsigned timeouts =
                reply_blocking ? L4_timeouts(L4_never, L4_zero_time)
                               : L4_timeouts(L4_zero_time, L4_zero_time);
            const L4_msg_tag_t answer_tag =
                L4_ipc(reply_to, L4_NILTHREAD, timeouts, &from);
            if (L4_ipc_failed(answer_tag))
            {
                // TODO: Properly log error
                continue;
            }
        }
    }
}

__attribute__((naked)) void _start()
{
    __asm__("movs r0, #0\n\t"
            "movs lr, r0\n\t"
            "ldr  r0, .Lmain_got\n\t"
            "movs r1, r9\n\t"
            "ldr  r0, [r0, r1]\n\t"
            "bx   r0\n\t"
            ".align 2\n"
            ".Lmain_got:\n\t"
            ".word %c[main](GOT)\n\t" ::[main] ""(main)
            : "r0", "r1");
}
