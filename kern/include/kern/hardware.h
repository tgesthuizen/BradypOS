#ifndef HARDWARE_H
#define HARDWARE_H

#define PPB_BASE 0xe0000000

#define ACTLR_OFFSET 0xe008
#define CPUID_OFFSET 0xed00
#define ICSR_OFFSET 0xed04
#define VTOR_OFFSET 0xed08
#define AIRCR_OFFSET 0xed0c
#define SCR_OFFSET 0xed10
#define CCR_OFFSET 0xed14
#define SHPR2_OFFSET 0xed1c
#define SHPR3_OFFSET 0xed20
#define SHCSR_OFFSET 0xed24
#define DFSR_OFFSET 0xed30

#define SYST_CSR 0xe010
#define SYST_RVR 0xe014
#define SYST_CVR 0xe018
#define SYST_CALIB 0xe01c

#define IO_BANK0_BASE 0x40014000
#define GPIO_BLOCK_SIZE 0x8
#define TARGET_GPIO 25
#define PIN_FUNC_SIO 0x5

#define SIO_BASE 0xd0000000
#define SIO_GPIO_OUT_SET 0x014
#define SIO_GPIO_OUT_XOR 0x01c

/* Kernel stack region: SCRATCH_X RAM on RP2040 (0x20040000-0x20041000).
 * KERN_STACK_REGION_BASE is used as:
 * - The initial MSP value in the vector table
 * - The r9 (GOT base) save slot: _start stores r9 at [KERN_STACK_REGION_BASE],
 *   ISRs and context switches restore r9 from [KERN_STACK_REGION_BASE]
 * - The bottom of the kernel stack region (MSP starts at
 *   KERN_STACK_REGION_BASE + KERN_STACK_REGION_SIZE and grows down)
 *
 * This must match the SCRATCH_X ORIGIN in boot/bootloader.ld and the
 * .set directives in kern/start.s. */
#define KERN_STACK_REGION_BASE 0x20040000
#define KERN_STACK_REGION_SIZE 0x200

/* Stack high-water canary pattern (issue #59): kern/start.s fills the
 * kernel stack region with this word at boot (skipping the r9 save slot
 * at KERN_STACK_REGION_BASE) and kern/systhread.c fills the kernel
 * thread's process stack; kern/stack_canary.c then scans both on every
 * systick for the deepest word that no longer matches. Must match the
 * .set in kern/start.s. Chosen to be unlike any pointer, small integer
 * or the SSP guard (kern/ssp/ssp.c) so stale data cannot alias it. */
#define KERN_STACK_CANARY_PATTERN 0xA5A5A5A5

#define STR_HELPER(x) #x
#define STR(x) STR_HELPER(x)

/* String-literal form of KERN_STACK_REGION_BASE for inline asm string
 * concatenation. Must stay a single identifier at the use site: spelling
 * STR(KERN_STACK_REGION_BASE) inline makes clang-format re-align the
 * surrounding asm block. */
#define KERN_STACK_REGION_BASE_STR STR(KERN_STACK_REGION_BASE)

#endif
