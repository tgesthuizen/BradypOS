#include <kern/debug.h>
#include <kern/interrupts.h>
#include <kern/kalarm.h>
#include <kern/platform.h>
#include <kern/stack_canary.h>
#include <kern/thread.h>
#include <stdbool.h>
#include <stddef.h>

static struct kalarm_event *next_event;
static unsigned long current_time;

void kalarm_init()
{
    current_time = 0;
    next_event = NULL;
}

void register_kalarm_event(struct kalarm_event *ev)
{
    /* Find the link *ins_ptr whose current target is the first event with
     * when >= ev->when (the successor); prev is its predecessor. */
    struct kalarm_event **ins_ptr = &next_event;
    struct kalarm_event *prev = NULL;
    while (*ins_ptr != NULL && (*ins_ptr)->when < ev->when)
    {
        prev = *ins_ptr;
        ins_ptr = &(*ins_ptr)->next;
    }
    struct kalarm_event *const next = *ins_ptr;
    kassert(next != ev);
    kassert(ev->prev == NULL && ev->next == NULL);
    ev->prev = prev;
    ev->next = next;
    if (next)
        next->prev = ev;
    *ins_ptr = ev;
}

void remove_kalarm_event(struct kalarm_event *ev)
{
    if (ev->prev == NULL && ev->next == NULL && next_event != ev)
        return; // Event is not registered
    if (ev->next)
        ev->next->prev = ev->prev;
    if (ev->prev)
        ev->prev->next = ev->next;
    else
        next_event = ev->next;
    ev->prev = NULL;
    ev->next = NULL;
}

void update_kalarm_event(struct kalarm_event *event, unsigned long when)
{
    remove_kalarm_event(event);
    event->when = when;
    register_kalarm_event(event);
}

static inline bool has_pending_kalarm()
{
    return next_event != NULL && next_event->when <= current_time;
}

static inline struct kalarm_event *pop_kalarm_event()
{
    struct kalarm_event *const next = next_event->next;
    if (next)
    {
        next->prev = NULL;
    }
    struct kalarm_event *const current = next_event;
    current->prev = current->next = NULL;
    next_event = next;
    return current;
}

static void request_next_thread(unsigned data)
{
    (void)data;
    request_reschedule(NULL);
}

static void unpause_thread(unsigned data)
{
    struct tcb_t *target = find_thread_by_global_id((L4_thread_id)data);
    if (!target)
    {
        panic("Processing unpause event for non-existent thread %#08x\n",
              (unsigned)target);
    }
    /* SysTick-ISR context: nestable PRIMASK save/restore (safe by
     * priority anyway -- SysTick priority 2 cannot be preempted by
     * PendSV priority 3 or the external IRQs priority 2 -- but wrapped
     * uniformly with all other heap-mutation sites; see the concurrency
     * note in kern/include/kern/irq.h). */
    const unsigned primask = save_and_disable_interrupts();
    set_thread_state(target, TS_RUNNABLE);
    restore_interrupts(primask);
    request_reschedule(NULL);
}

void do_ipc_timeout(unsigned data);

static void (*kalarm_event_funcs[])(unsigned data) = {
    request_next_thread, unpause_thread, do_ipc_timeout};

static __attribute__((used)) void __isr_systick()
{
    dbg_log(DBG_INTERRUPT, "Executing systick\n");
    /* Stack high-water canary (issue #59): sample both kernel stacks
     * once per tick, early in the ISR so the measurement carries as
     * little of this handler's own frame as possible. */
    stack_canary_check();
    ++current_time;
    while (has_pending_kalarm())
    {
        struct kalarm_event *const ev = pop_kalarm_event();
        kalarm_event_funcs[ev->type](ev->data);
    }
}
DECLARE_ISR(isr_systick, __isr_systick)

unsigned long get_current_time() { return current_time; }
