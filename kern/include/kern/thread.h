#ifndef BRADYPOS_KERN_TASK_H
#define BRADYPOS_KERN_TASK_H

#include <kern/kalarm.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <stdbool.h>

enum thread_state_t
{
    TS_INACTIVE,
    TS_ACTIVE,
    TS_RUNNABLE,
    TS_SVC_BLOCKED,
    TS_RECV_BLOCKED,
    TS_SEND_BLOCKED,
    /* Send phase of an IPC completed by a partner's receive; the
     * thread's own receive phase still has to run. Kernel-internal
     * transient state: invisible to IPC partner walks (they match
     * TS_SEND_BLOCKED/TS_RECV_BLOCKED only) and never inserted into
     * the scheduler heap, so the thread can neither be matched again
     * nor scheduled while its receive phase is pending. Cleared
     * within the same syscall by the iterative completion drain in
     * syscall_ipc() (kern/syscall/ipc.c). */
    TS_IPC_COMPLETING,
};

enum thread_context_registers
{
    THREAD_CTX_R8,
    THREAD_CTX_R9,
    THREAD_CTX_R10,
    THREAD_CTX_R11,
    THREAD_CTX_R4,
    THREAD_CTX_R5,
    THREAD_CTX_R6,
    THREAD_CTX_R7,
};

enum thread_context_stack_registers
{
    THREAD_CTX_STACK_R0,
    THREAD_CTX_STACK_R1,
    THREAD_CTX_STACK_R2,
    THREAD_CTX_STACK_R3,
    THREAD_CTX_STACK_R12,
    THREAD_CTX_STACK_LR,
    THREAD_CTX_STACK_PC,
    THREAD_CTX_STACK_PSR,
    THREAD_CTX_STACK_WORD_COUNT,
};

struct thread_context_t
{
    unsigned sp;
    unsigned ret;
    unsigned r[8];
};

struct as_t;

struct tcb_t
{
    L4_thread_id global_id;
    L4_thread_id local_id;
    enum thread_state_t state;
    struct thread_context_t ctx;
    struct as_t *as;
    L4_utcb_t *utcb;
    unsigned priority;
    /* Enqueue sequence number for the scheduler heap: stamps when the
     * thread last became runnable, used to break priority ties in FIFO
     * order (see compare_thread_schedule_order in kern/thread.c). */
    unsigned sched_seq;
    L4_thread_id pager;
    L4_thread_id scheduler;

    L4_thread_id ipc_from;
    struct kalarm_event kevent;

    /* Set while the thread is parked in a kernel-generated pagefault
     * IPC (L4 X.2 §7.3): the thread looks like a blocked sender to its
     * pager (TS_SEND_BLOCKED) and then like a blocked receiver awaiting
     * the pager's map/grant reply (TS_RECV_BLOCKED). The IPC path
     * diverts such threads from the normal receive-phase handling. */
    bool fault_ipc;

    struct tcb_t *next_sibling;
    struct tcb_t *prev_sibling;
};

void init_thread_system();
/* Find a thread by full global ID, checking version bits (L4 X.2
 * p.14: "The microkernel checks version fields whenever a thread is
 * accessed through its global thread ID"). */
struct tcb_t *find_thread_by_global_id(L4_thread_id id);
/* Find a thread by thread number only, ignoring version bits.
 * L4 X.2 p.23 (ThreadControl): "Only the thread number is effectively
 * used to address the thread." Used exclusively by the ThreadControl
 * syscall handler. */
struct tcb_t *find_thread_by_thread_no(L4_thread_id id);
struct tcb_t *get_thread_by_index(unsigned idx);
unsigned get_thread_count();
unsigned get_tcb_index(struct tcb_t *tcb);
struct tcb_t *create_thread(L4_thread_id global_id);
void request_reschedule(struct tcb_t *target);
void set_thread_state(struct tcb_t *thread, enum thread_state_t state);
void set_thread_priority(struct tcb_t *thread, unsigned priority);
void delete_thread(struct tcb_t *thread);
void write_utcb(struct tcb_t *thread);
struct tcb_t *get_current_thread();
__attribute__((noreturn)) void start_scheduling();

#endif
