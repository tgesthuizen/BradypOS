#ifndef BRADYPOS_PLATFORM_H
#define BRADYPOS_PLATFORM_H

#include <kern/hardware.h>
#include <stdint.h>

extern const uintptr_t __vector[];
extern void _start();

inline void enable_interrupts() { __asm__ volatile("cpsie i" ::: "memory"); }
inline void disable_interrupts() { __asm__ volatile("cpsid i" ::: "memory"); }
/* PRIMASK save/disable and restore helpers for nestable critical
 * sections. Plain cpsid i / cpsie i pairs do NOT nest safely: an inner
 * cpsie i re-enables interrupts while an outer critical section still
 * needs them disabled. save_and_disable_interrupts() returns the
 * previous PRIMASK value and restore_interrupts() puts it back, so
 * critical sections built on this pair nest correctly at any depth
 * (an inner save observes the outer section's disabled state and
 * restores exactly that). Use this pair for every runtime critical
 * section that can be reached from more than one context; plain
 * cpsid/cpsie is only safe where nesting is impossible (boot, SVC
 * entry). See the concurrency note in kern/include/kern/irq.h. */
inline unsigned save_and_disable_interrupts()
{
    unsigned primask;
    __asm__ volatile("mrs %0, primask\n\t"
                     "cpsid i"
                     : "=l"(primask)
                     :
                     : "memory");
    return primask;
}
inline void restore_interrupts(unsigned primask)
{
    __asm__ volatile("msr primask, %0" : : "l"(primask) : "memory");
}
inline void dsb() { asm volatile("dsb" ::: "memory"); }
inline void isb() { asm volatile("isb" ::: "memory"); }
inline unsigned *get_msp()
{
    unsigned *res;
    asm volatile("mrs %0, msp" : "=l"(res)::"memory");
    return res;
}
inline unsigned *get_psp()
{
    unsigned *res;
    asm volatile("mrs %0, psp" : "=l"(res)::"memory");
    return res;
}
#endif
