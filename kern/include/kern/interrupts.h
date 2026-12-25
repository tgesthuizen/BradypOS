#ifndef BRADYPOS_KERN_NVIC_H
#define BRADYPOS_KERN_NVIC_H

#include <kern/hardware.h>
#include <stdbool.h>

enum exception_nums
{
    EXC_RESET = 1,
    EXC_NMI = 2,
    EXC_HARD_FAULT = 3,
    EXC_SVCALL = 11,
    EXC_PENDSV = 14,
    EXC_SYSTICK = 15,
    EXC_EXTERNAL_BASE = 16,
};

/* EXC_RETURN values for ARMv6-M (Cortex-M0+, RP2040).
 *
 * WARNING: The EXC_RETURN bit layout differs on ARMv8-M (Cortex-M33,
 * RP2350). On ARMv6-M:
 *   bit 2: SPSEL (0=MSP, 1=PSP)
 *   bit 3: Mode  (0=Handler, 1=Thread)
 *
 * On ARMv8-M:
 *   bit 2: Mode  (0=Handler, 1=Thread)
 *   bit 3: FType (0=integer, 1=FP)
 *   bit 4: SPSEL (0=MSP, 1=PSP)
 *   bit 5: DCRS
 *
 * The values below are correct for ARMv6-M but MUST be audited when
 * porting to ARMv8-M. For example, 0xFFFFFFF9 means "Thread, MSP" on
 * ARMv6-M but "Handler, PSP, FP" on ARMv8-M. */
enum exception_return_codes
{
    EXCEPTION_RETURN_TO_HANDLER_ON_MAIN_STACK = 0xFFFFFFF1,
    EXCEPTION_RETURN_TO_THREAD_ON_MAIN_STACK = 0xFFFFFFF9,
    EXCEPTION_RETURN_TO_THREAD_ON_PROCESS_STACK = 0xFFFFFFFD,
};

static inline unsigned irq_to_exception_number(unsigned irq_num)
{
    return EXC_EXTERNAL_BASE + irq_num;
}

void interrupts_init();

bool nvic_is_enabled(unsigned interrupt);
void nvic_set_enabled(unsigned interrupt, bool enabled);
bool nvic_is_pending(unsigned interrupt);
void nvic_set_pending(unsigned interrupt, bool pends);

// Save/restore r9 (GOT base) via the slot at KERN_STACK_REGION_BASE.
// _start stores the kernel GOT base at [KERN_STACK_REGION_BASE]; ISRs
// restore it from there before calling C code and save it back after.
#ifndef NDEBUG
#define DECLARE_ISR(isr, func)                                                 \
    __attribute__((naked)) void isr()                                          \
    {                                                                          \
        asm("movs r0, r9\n\t"                                                  \
            "push {r0, lr}\n\t"                                                \
            ".cfi_def_cfa_offset 8\n\t"                                        \
            ".cfi_offset 9, -8\n\t"                                            \
            ".cfi_offset 14, -4\n\t"                                           \
            "ldr r0, =" STR(KERN_STACK_REGION_BASE) "\n\t"                     \
            "ldr r0, [r0]\n\t"                                                 \
            "mov r9, r0\n\t"                                                   \
            "bl " #func "\n\t"                                                 \
            "pop {r0}\n\t"                                                     \
            "movs r9, r0\n\t"                                                  \
            "pop {pc}\n\t"                                                     \
            ".pool\n\t");                                                      \
    }
#else
#define DECLARE_ISR(isr, func)                                                 \
    __attribute__((naked)) void isr()                                          \
    {                                                                          \
        asm("movs r0, r9\n\t"                                                  \
            "push {r0, lr}\n\t"                                                \
            "ldr r0, =" STR(KERN_STACK_REGION_BASE) "\n\t"                     \
            "ldr r0, [r0]\n\t"                                                 \
            "mov r9, r0\n\t"                                                   \
            "bl " #func "\n\t"                                                 \
            "pop {r0}\n\t"                                                     \
            "movs r9, r0\n\t"                                                  \
            "pop {pc}\n\t"                                                     \
            ".pool\n\t");                                                      \
    }

#endif
#endif
