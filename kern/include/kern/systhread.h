#ifndef BRADYPOS_KERN_SYSTHREAD_H
#define BRADYPOS_KERN_SYSTHREAD_H

#include <kern/thread.h>

enum
{
    IDLE_STACK_SIZE = 128,
    /* Kernel thread process stack (deferred syscalls/IPC/pagefault
     * chains run here via softirq_execute). 1024 bytes, not 512: with
     * mapping provenance (kern/memory.c as_map/map_item_effect frames)
     * the deepest chain -- syscall_ipc -> do_ipc -> ipc_send ->
     * copy_payload -> map_item_effect -> as_map, reached during root's
     * program loads and map-item delivery -- measures 464 bytes on a
     * Debug (-O0) build, leaving only 48 bytes of headroom in 512.
     * 1024 keeps that chain at ~45% and leaves room for future frame
     * growth; the stack high-water canary (issue #59) monitors it.
     * Cost: +512 bytes of bss (0.2% of the RP2040's 264 KiB SRAM). */
    KERN_STACK_SIZE = 1024,
};

/* Process stack of the kernel thread (kern_task), defined in
 * kern/systhread.c. Exported so the stack high-water canary
 * (kern/stack_canary.c) can fill and scan it. */
extern unsigned char kern_stack[KERN_STACK_SIZE];

void create_sys_threads();
struct tcb_t *get_kernel_tcb();
struct tcb_t *get_root_tcb();

#endif
