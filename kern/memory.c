#include <kern/debug.h>
#include <kern/memory.h>
#include <kern/platform.h>
#include <kern/thread.h>
#include <l4/errors.h>
#include <l4/kip.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <stddef.h>

/* EXC_RETURN bits on ARMv6-M (RP2040): bit 2 = SPSEL (0=MSP, 1=PSP),
 * bit 3 = Mode (0=Handler, 1=Thread). ARMv8-M (RP2350) reassigns these
 * (bit 2=Mode, bit 3=FType, bit 4=SPSEL) — update when porting. */
#define EXC_RETURN_SPSEL_BIT 2
#define EXC_RETURN_MODE_BIT 3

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

/* --- AS thread sibling list --------------------------------------------- */

/* Every address space maintains a doubly-linked list of the threads
 * living in it, headed by as->first_thread and chained via
 * tcb->next_sibling/prev_sibling. AS-wide operations (local/anylocal
 * IPC partner searches in kern/syscall/ipc.c) walk this list, so every
 * insertion, removal and address-space move must keep the head pointer
 * and the back-links consistent. A thread with tcb->as == NULL is in
 * no list and must carry NULL sibling pointers.
 *
 * The list order is observable: the IPC partner walks take the FIRST
 * viable match, and find_ipc_partner_local matches local ids coarsely
 * (L4_same_threads compares thread numbers, i.e. id >> 14, so UTCB
 * addresses within one 16 KiB block collide). Insertion therefore
 * preserves the relative order of the threads already in the list:
 * as_add_thread appends at the tail, and the thread_control create
 * path keeps its historical insert-after-the-space-specifier position.
 * (Fixing the coarse local-id match itself is out of scope here.) */

void as_add_thread(struct as_t *as, struct tcb_t *tcb)
{
    kassert(as != NULL && tcb != NULL && tcb->as == as);
    tcb->next_sibling = NULL;
    tcb->prev_sibling = NULL;
    if (as->first_thread == NULL)
    {
        as->first_thread = tcb;
        return;
    }
    struct tcb_t *tail = as->first_thread;
    while (tail->next_sibling != NULL)
        tail = tail->next_sibling;
    tail->next_sibling = tcb;
    tcb->prev_sibling = tail;
}

void as_remove_thread(struct as_t *as, struct tcb_t *tcb)
{
    kassert(as != NULL && tcb != NULL && tcb->as == as);
    if (tcb->prev_sibling != NULL)
        tcb->prev_sibling->next_sibling = tcb->next_sibling;
    else
        as->first_thread = tcb->next_sibling;
    if (tcb->next_sibling != NULL)
        tcb->next_sibling->prev_sibling = tcb->prev_sibling;
    tcb->next_sibling = NULL;
    tcb->prev_sibling = NULL;
}

struct as_t *create_as(struct tcb_t *owner)
{
    unsigned as_idx = alloc_as();
    if (as_idx == MAX_ADDRESS_SPACES)
    {
        panic("Could not allocate new address space");
    }
    struct as_t *result = &as_pool[as_idx];
    result->first_thread = owner;
    result->utcb_page = L4_nilpage;
    result->ref_count = 1;
    /* The owner heads the new AS's sibling list; it must not carry
     * stale links from a previous life in another list. */
    if (owner != NULL)
    {
        owner->next_sibling = NULL;
        owner->prev_sibling = NULL;
    }
    return result;
}

void free_as(struct as_t *as)
{
    const unsigned idx = as - as_pool;
    kassert(idx < MAX_ADDRESS_SPACES);
    kassert((as_allocated & (1u << idx)) != 0);
    kassert(as->ref_count == 0);
    as_allocated &= ~(1u << idx);
    as->first_thread = NULL;
    as->utcb_page = L4_nilpage;
}

static __attribute__((used)) void __isr_hardfault(unsigned lr)
{
    dbg_log(DBG_INTERRUPT, "Executing HardFault\n");

    const bool fault_in_thread_mode = (lr & (1 << EXC_RETURN_MODE_BIT)) != 0;
    const bool uses_psp = (lr & (1 << EXC_RETURN_SPSEL_BIT)) != 0;

    if (!fault_in_thread_mode)
    {
        goto critical_fault;
    }
    struct tcb_t *const current_thread = get_current_thread();
    if (L4_thread_no(current_thread->global_id) < L4_USER_THREAD_START)
    {
        goto critical_fault;
    }

    dbg_log(DBG_SCHEDULE, "Hardfault in user thread %#08x, killing it\n",
            current_thread->global_id);
    if (L4_thread_no(current_thread->global_id) == L4_USER_THREAD_START)
    {
        panic("The root thread died!\n");
    }
    delete_thread(current_thread);
    request_reschedule(NULL);
    return;

critical_fault:
    unsigned *const faulted_sp = uses_psp ? get_psp() : get_msp();
    dbg_printf(
        "Context stored to %s\n"
        "mode:\t%s\n"
        "SP:\t0x%08x\n"
        "PSR:\t0x%08x\n"
        "r0:\t0x%08x\n"
        "r1:\t0x%08x\n"
        "r2:\t0x%08x\n"
        "r3:\t0x%08x\n"
        "r12:\t0x%08x\n"
        "lr:\t0x%08x\n"
        "pc:\t0x%08x\n",
        uses_psp ? "PSP" : "MSP", fault_in_thread_mode ? "thread" : "handler",
        (unsigned)faulted_sp, faulted_sp[THREAD_CTX_STACK_PSR],
        faulted_sp[THREAD_CTX_STACK_R0], faulted_sp[THREAD_CTX_STACK_R1],
        faulted_sp[THREAD_CTX_STACK_R2], faulted_sp[THREAD_CTX_STACK_R3],
        faulted_sp[THREAD_CTX_STACK_R12], faulted_sp[THREAD_CTX_STACK_LR],
        faulted_sp[THREAD_CTX_STACK_PC]);

    panic("!!! PANIC: Hardfault triggered\n");
}

__attribute__((naked)) void isr_hardfault()
{
    asm("movs r0, r9\n\t"
        "movs r1, lr\n\t"
        "push {r0, lr}\n\t"
#ifndef NDEBUG
        ".cfi_def_cfa_offset 8\n\t"
        ".cfi_offset 9, -8\n\t"
        ".cfi_offset 14, -4\n\t"
#endif
        "ldr r0, =" KERN_STACK_REGION_BASE_STR "\n\t"
        "ldr r0, [r0]\n\t"
        "movs r9, r0\n\t"
        "movs r0, r1\n\t"
        "bl __isr_hardfault\n\t"
        "pop {r0}\n\t"
        "movs r9, r0\n\t"
        "pop {pc}\n\t");
}
