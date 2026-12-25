#include "kern/hardware.h"
#include <kern/interrupts.h>

#define NVIC_ISER 0xE000E100
#define NVIC_ICER 0xE000E180
#define NVIC_ISPR 0xE000E200
#define NVIC_ICPR 0xE000E280
#define NVIC_IPRn 0xE000E400

/* Set the priority for an external interrupt.
 * FIX (bug #6): The original used (interrupt & 3) << 4 for the byte lane
 * (16-bit lanes instead of 8-bit bytes) and a 9-bit mask. Callers also
 * pre-shifted the priority (<< 30) which was then shifted AGAIN inside
 * this function — double shifting. Now callers pass unshifted priorities
 * (0-3) and this function computes the correct bit position:
 * byte_lane = (interrupt & 3) * 8, priority in top 2 bits of the byte. */
static void nvic_set_priority(unsigned interrupt, unsigned prio)
{
    const unsigned register_idx = interrupt / 4;
    const unsigned byte_lane = (interrupt & 3)
                               << 3;           /* byte offset in register */
    const unsigned prio_shift = byte_lane + 6; /* top 2 bits of the byte */
    const unsigned register_mask = ~(0xFFu << byte_lane);
    volatile unsigned *const target_register =
        &((volatile unsigned *)NVIC_IPRn)[register_idx];
    unsigned value = *target_register;
    value &= register_mask;
    value |= (prio & 0x3u) << prio_shift;
    *target_register = value;
}

enum
{
    SVCALL_PRIORITY = 1,
    PENDSV_PRIORITY = 3,
    SYSTICK_PRIORITY = 2,
    DEFAULT_IRQ_PRIORITY = 2,
};

void interrupts_init()
{
    // FIX (bug #6): Pass unshifted priority — nvic_set_priority now handles
    // the bit positioning internally. The original pre-shifted (<< 30) which
    // was then shifted again inside nvic_set_priority, causing hardfaults.
    for (int i = 0; i < 32; ++i)
        nvic_set_priority(i, DEFAULT_IRQ_PRIORITY);
    // Disable all IRQs
    *(volatile unsigned *)NVIC_ICER = ~0;
    *(volatile unsigned *)(PPB_BASE + SHPR2_OFFSET) = (SVCALL_PRIORITY << 30);
    *(volatile unsigned *)(PPB_BASE + SHPR3_OFFSET) =
        (PENDSV_PRIORITY << 22) | (SYSTICK_PRIORITY << 30);
}

bool nvis_is_enabled(unsigned interrupt)
{
    return (*(volatile unsigned *)NVIC_ISER >> interrupt) & 1;
}
void nvic_set_enabled(unsigned interrupt, bool enabled)
{
    volatile unsigned *target =
        (volatile unsigned *)(enabled ? NVIC_ISER : NVIC_ICER);
    *target = 1 << interrupt;
}
bool nvic_is_pending(unsigned interrupt)
{
    return (*(volatile unsigned *)NVIC_ISPR >> interrupt) & 1;
}
void nvic_set_pending(unsigned interrupt, bool pends)
{
    volatile unsigned *target =
        (volatile unsigned *)(pends ? NVIC_ISPR : NVIC_ICPR);
    *target = 1 << interrupt;
}
