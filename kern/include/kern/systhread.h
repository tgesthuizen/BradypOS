#ifndef BRADYPOS_KERN_SYSTHREAD_H
#define BRADYPOS_KERN_SYSTHREAD_H

#include <kern/thread.h>

enum
{
    IDLE_STACK_SIZE = 128,
    KERN_STACK_SIZE = 512,
};

/* Process stack of the kernel thread (kern_task), defined in
 * kern/systhread.c. Exported so the stack high-water canary
 * (kern/stack_canary.c) can fill and scan it. */
extern unsigned char kern_stack[KERN_STACK_SIZE];

void create_sys_threads();
struct tcb_t *get_kernel_tcb();
struct tcb_t *get_root_tcb();

#endif
