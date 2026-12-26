#include <kern/hardware.h>
#include <kern/interrupts.h>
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

/* C body of the external-IRQ handler (kern/irq.c): masks the NVIC
 * line, latches the IRQ and defers delivery to the kernel thread. */
extern void external_irq_handler(unsigned irq);

/* Single entry point for all 32 external IRQs: the IRQ number is read
 * from IPSR. The body is tiny (mask + latch + softirq schedule) because
 * ISRs run on the 512-byte main stack; delivery happens on the kernel
 * thread. */
__attribute__((naked)) void isr_external_irq()
{
    __asm__ volatile("mrs r0, ipsr\n\t"
                     "sub r0, #16\n\t"
                     ".global unhandled_user_irq_num_in_r0\n"
                     ".hidden unhandled_user_irq_num_in_r0\n"
                     "unhandled_user_irq_num_in_r0:\n\t"
                     /* Save the user GOT base (r9) and lr, restore the
                      * kernel GOT base, call the C handler with the IRQ
                      * number in r0. */
                     "movs r1, r9\n\t"
                     "push {r1, lr}\n\t"
                     "ldr r1, =" KERN_STACK_REGION_BASE_STR "\n\t"
                     "ldr r1, [r1]\n\t"
                     "mov r9, r1\n\t"
                     "bl external_irq_handler\n\t"
                     "pop {r1}\n\t"
                     "movs r9, r1\n\t"
                     "pop {pc}\n\t"
                     ".pool\n\t"
                     :
                     :
                     : "r0", "r1");
}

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
