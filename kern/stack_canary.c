#include <kern/debug.h>
#include <kern/hardware.h>
#include <kern/stack_canary.h>
#include <kern/systhread.h>
#include <l4/kip.h>

extern L4_kip_t the_kip;

/* High-water marks in bytes, mirrored into the KIP on every check (see
 * kern/include/kern/stack_canary.h for how to read them). */
volatile unsigned kern_stack_high_water;
volatile unsigned kern_thread_stack_high_water;

enum
{
    /* Panic when a stack's sampled usage reaches 90 percent of its size,
     * so a future overflow fails loudly instead of silently corrupting
     * memory. Sampling happens once per systick tick, so a chain that
     * exceeds the threshold and unwinds within one tick interval is not
     * caught -- the canary bounds the damage, it cannot prove absence. */
    STACK_CANARY_PANIC_PERCENT = 90,
};

void stack_canary_fill(void *stack_low, unsigned size)
{
    volatile unsigned *word = (volatile unsigned *)stack_low;
    const volatile unsigned *const end =
        (const volatile unsigned *)((unsigned)stack_low + size);
    while (word < end)
        *word++ = KERN_STACK_CANARY_PATTERN;
}

/* Bytes of [low, high) that have been overwritten at least once: scan
 * from the low end while words still match the pattern; the first
 * mismatch is the deepest word ever touched, and everything from there
 * to the stack top (high) counts as used. Returns 0 when the pattern is
 * intact all the way up. */
static unsigned stack_bytes_used(const volatile unsigned *low,
                                 const volatile unsigned *high)
{
    while (low < high && *low == KERN_STACK_CANARY_PATTERN)
        ++low;
    return (unsigned)high - (unsigned)low;
}

static void update_high_water(const char *name, volatile unsigned *high_water,
                              unsigned used, unsigned size)
{
    if (used <= *high_water)
        return;
    *high_water = used;
    dbg_printf("kern: %s stack high-water: %u/%u bytes\n", name, used, size);
    if (used >= (size * STACK_CANARY_PANIC_PERCENT) / 100)
        panic("kern: %s stack usage at %u of %u bytes (>= %u%%) -- stack "
              "overflow imminent\n",
              name, used, size, STACK_CANARY_PANIC_PERCENT);
}

void stack_canary_check(void)
{
    /* Exception stack at KERN_STACK_REGION_BASE: word 0 is the r9 (GOT
     * base) save slot written by _start and the ISRs (kern/start.s,
     * kern/interrupts.h), so the scan starts at word 1. */
    const unsigned exc_used = stack_bytes_used(
        (const volatile unsigned *)(KERN_STACK_REGION_BASE + 4),
        (const volatile unsigned *)(KERN_STACK_REGION_BASE +
                                    KERN_STACK_REGION_SIZE));
    update_high_water("kernel", &kern_stack_high_water, exc_used,
                      KERN_STACK_REGION_SIZE);

    /* Kernel thread process stack: deferred syscalls (IPC & co, see
     * softirq_svc in kern/syscall.c) and the pagefault IPC run here. */
    const unsigned thread_used = stack_bytes_used(
        (const volatile unsigned *)kern_stack,
        (const volatile unsigned *)(kern_stack + KERN_STACK_SIZE));
    update_high_water("kernel thread", &kern_thread_stack_high_water,
                      thread_used, KERN_STACK_SIZE);

    the_kip.kern_stack_high_water = kern_stack_high_water;
    the_kip.kern_thread_stack_high_water = kern_thread_stack_high_water;
}
