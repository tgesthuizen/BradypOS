#include <kern/hardware.h>
#include <stdint.h>

extern void _start();

static __attribute__((naked)) void isr_invalid()
{
    __asm__ volatile("bkpt #0\n"
                     "b .\n\t");
}
void __attribute__((weak, alias("isr_invalid"))) isr_nmi();
void __attribute__((weak, alias("isr_invalid"))) isr_hardfault();
void __attribute__((weak, alias("isr_invalid"))) isr_systick();
void __attribute__((weak, alias("isr_invalid"))) isr_svcall();
void __attribute__((weak, alias("isr_invalid"))) isr_pendsv();

/* All 32 external IRQ slots share one entry point (defined in
 * kern/irq.c, same translation unit as its C body so that LTO keeps
 * the asm-only reference alive -- the DECLARE_ISR pattern). The weak
 * alias mirrors the other vector entries: the strong definition in
 * kern/irq.c wins at link time, and a missing definition would fall
 * back to the bkpt halt instead of a link error. */
void __attribute__((weak, alias("isr_invalid"))) isr_external_irq();

/**
 * The ARMv6m architecture reference manual says that the VTOR register has the
 * lower 6 bits zeroed out. However, it allows for implementations to require
 * even higher alignments of the vector data structure.
 * For the RP2040, this alignment is indeed increased to 2^8, as the first byte
 * of the VTOR register will always read as zero.
 */
const uintptr_t __vector[]
    __attribute__((aligned(1 << 8), section(".data.vector"))) = {
        KERN_STACK_REGION_BASE, (uintptr_t)_start, (uintptr_t)isr_nmi,
        (uintptr_t)isr_hardfault, (uintptr_t)isr_invalid,
        (uintptr_t)isr_invalid, (uintptr_t)isr_invalid, (uintptr_t)isr_invalid,
        (uintptr_t)isr_invalid, (uintptr_t)isr_invalid, (uintptr_t)isr_invalid,
        (uintptr_t)isr_svcall, (uintptr_t)isr_invalid, (uintptr_t)isr_invalid,
        (uintptr_t)isr_pendsv, (uintptr_t)isr_systick,
        /* 32 external IRQ slots (NVIC inputs 0..31), all served by the
         * common dispatcher that reads the IRQ number from IPSR. */
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq,
        (uintptr_t)isr_external_irq, (uintptr_t)isr_external_irq};
