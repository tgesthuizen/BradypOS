#ifndef BRADYPOS_KERN_STACK_CANARY_H
#define BRADYPOS_KERN_STACK_CANARY_H

/* Stack high-water canary for the kernel stacks (issue #59).
 *
 * Both 512-byte kernel stacks are filled with KERN_STACK_CANARY_PATTERN
 * at boot -- the exception stack at KERN_STACK_REGION_BASE in
 * kern/start.s, the kernel thread's process stack (kern_stack) here in
 * create_sys_threads() -- and stack_canary_check() scans them on every
 * systick tick (called from __isr_systick in kern/kalarm.c). The scan
 * walks each stack from its low end while words still match the pattern;
 * the first mismatching word is the deepest point any execution has
 * reached, so the high-water mark is (stack top - that word).
 *
 * How to read the high-water values:
 * - From userspace: the KIP words kern_stack_high_water and
 *   kern_thread_stack_high_water (include/l4/kip.h), obtained via
 *   L4_kernel_interface(). Units are bytes.
 * - On hardware with gdb: the globals kern_stack_high_water and
 *   kern_thread_stack_high_water below (bytes).
 * - On semihosting builds: a dbg_printf line is emitted whenever a mark
 *   grows.
 * Usage at or above STACK_CANARY_PANIC_PERCENT of a stack's size panics
 * loudly instead of silently corrupting memory.
 */

/* Fill [stack_low, stack_low + size) with the canary pattern. `stack_low`
 * must be word-aligned and `size` a multiple of 4. Called at boot before
 * the stack is used. */
void stack_canary_fill(void *stack_low, unsigned size);

/* Scan both kernel stacks and update the high-water marks. Called from
 * the systick handler every 10 ms; the cost is bounded (two scans of at
 * most 127 word compares each). Panics when a stack's usage reaches the
 * panic threshold. */
void stack_canary_check(void);

#endif
