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

/* EXC_RETURN values for ARMv6-M (RP2040): bit 2 = SPSEL, bit 3 = Mode.
 * ARMv8-M (RP2350) uses a different layout (bit 2=Mode, bit 3=FType,
 * bit 4=SPSEL), so these must be audited when porting: 0xFFFFFFF9 means
 * "Thread,MSP" here but "Handler,PSP,FP" on ARMv8-M. */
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

/* Pends a PendSV exception (ICSR.PENDSVSET, bit 28) without touching
 * the scheduler's schedule_target. Safe from any exception context;
 * the external-IRQ ISR uses it to defer all delivery work to PendSV/
 * kernel-thread context instead of mutating scheduler state itself. */
void pend_pendsv();

// ISRs restore the kernel GOT base (r9) from the slot at
// KERN_STACK_REGION_BASE, where _start saved it, and save it back after.
#ifndef NDEBUG
#define DECLARE_ISR(isr, func)                                                 \
    __attribute__((naked)) void isr()                                          \
    {                                                                          \
        asm("movs r0, r9\n\t"                                                  \
            "push {r0, lr}\n\t"                                                \
            ".cfi_def_cfa_offset 8\n\t"                                        \
            ".cfi_offset 9, -8\n\t"                                            \
            ".cfi_offset 14, -4\n\t"                                           \
            "ldr r0, =" KERN_STACK_REGION_BASE_STR "\n\t"                      \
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
            "ldr r0, =" KERN_STACK_REGION_BASE_STR "\n\t"                      \
            "ldr r0, [r0]\n\t"                                                 \
            "mov r9, r0\n\t"                                                   \
            "bl " #func "\n\t"                                                 \
            "pop {r0}\n\t"                                                     \
            "movs r9, r0\n\t"                                                  \
            "pop {pc}\n\t"                                                     \
            ".pool\n\t");                                                      \
    }

#endif

/* Variant of DECLARE_ISR for handlers that need the interrupted context's
 * r7. The L4 syscall wrappers (include/l4/*.h) pass the syscall number in
 * r7 ("movs r7, #id; svc #0"), and the SVC handler must see the value the
 * interrupted context had. That read cannot be done from C through a
 * register asm variable: GCC may clobber r7 in the handler's prologue
 * before the read is scheduled. Thumb-1 cannot push r8-r11 directly, so
 * -O3/LTO builds shuffle them through low registers (e.g. `mov r7, sl`);
 * that destroyed the syscall number, made the SVC ISR switch on garbage,
 * defer SYS_THREAD_SWITCH/SYS_SYSTEM_CLOCK to the kernel thread and panic
 * there. Hand-written asm in this naked wrapper runs before any
 * compiler-generated code, so it captures r7 reliably and passes it in r0:
 * the handler receives the syscall number as its first argument, which the
 * ABI guarantees to be intact when the C code reads it. */
#ifndef NDEBUG
#define DECLARE_ISR_R7_ARG(isr, func)                                          \
    __attribute__((naked)) void isr()                                          \
    {                                                                          \
        asm("movs r0, r9\n\t"                                                  \
            "push {r0, lr}\n\t"                                                \
            ".cfi_def_cfa_offset 8\n\t"                                        \
            ".cfi_offset 9, -8\n\t"                                            \
            ".cfi_offset 14, -4\n\t"                                           \
            "ldr r0, =" KERN_STACK_REGION_BASE_STR "\n\t"                      \
            "ldr r0, [r0]\n\t"                                                 \
            "mov r9, r0\n\t"                                                   \
            "movs r0, r7\n\t"                                                  \
            "bl " #func "\n\t"                                                 \
            "pop {r0}\n\t"                                                     \
            "movs r9, r0\n\t"                                                  \
            "pop {pc}\n\t"                                                     \
            ".pool\n\t");                                                      \
    }
#else
#define DECLARE_ISR_R7_ARG(isr, func)                                          \
    __attribute__((naked)) void isr()                                          \
    {                                                                          \
        asm("movs r0, r9\n\t"                                                  \
            "push {r0, lr}\n\t"                                                \
            "ldr r0, =" KERN_STACK_REGION_BASE_STR "\n\t"                      \
            "ldr r0, [r0]\n\t"                                                 \
            "mov r9, r0\n\t"                                                   \
            "movs r0, r7\n\t"                                                  \
            "bl " #func "\n\t"                                                 \
            "pop {r0}\n\t"                                                     \
            "movs r9, r0\n\t"                                                  \
            "pop {pc}\n\t"                                                     \
            ".pool\n\t");                                                      \
    }
#endif

#endif
