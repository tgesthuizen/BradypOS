#ifndef BRADYPOS_KERN_SYSCALL_H
#define BRADYPOS_KERN_SYSCALL_H

#include <kern/platform.h>
#include <kern/thread.h>
#include <l4/space.h>
#include <stddef.h>

extern struct tcb_t *caller;

inline void unblock_caller()
{
    /* Runs on the kernel thread (thread mode) from the syscall
     * handlers: nestable PRIMASK save/restore, see the concurrency
     * note in kern/include/kern/irq.h. */
    const unsigned primask = save_and_disable_interrupts();
    set_thread_state(caller, TS_RUNNABLE);
    restore_interrupts(primask);
}

void syscall_thread_control();
void syscall_space_control();
void syscall_ipc();
void syscall_unmap();
void syscall_schedule();

/* Softirq handlers (run on the kernel thread). */
void softirq_svc();
void softirq_pagefault();

bool fpage_contains_object(L4_fpage_t page, void *object_base,
                           size_t object_size);

#endif
