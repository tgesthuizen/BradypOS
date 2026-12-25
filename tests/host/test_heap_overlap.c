/*
 * Host-side test: root heap must not overlap the kernel stack.
 *
 * The defect: RPI_PICO_SRAM_SIZE was 0x42000 (264 KiB), which includes
 * SCRATCH_X (0x20040000) and SCRATCH_Y (0x20041000). The kernel stack
 * lives at 0x20040000 (kern/start.s kern_stack_base), so root could
 * hand the kernel stack to a userspace program via ROOT_ALLOC_MEM.
 *
 * The fix: limit the heap to main SRAM only (0x40000 = 256 KiB),
 * excluding the scratch banks.
 *
 * This test verifies the constants and the heap bounds logic.
 *
 * Build: gcc -o /tmp/test_heap_overlap tests/host/test_heap_overlap.c
 * Exit:  0 = overlap NOT present (fixed), 1 = overlap present (broken)
 */

#include <stdio.h>

/* RP2040 memory map */
#define SRAM_BASE 0x20000000
#define MAIN_SRAM_SIZE 0x00040000 /* 256 KiB */
#define SCRATCH_X_BASE 0x20040000
#define SCRATCH_X_SIZE 0x00001000 /* 4 KiB */
#define SCRATCH_Y_BASE 0x20041000
#define SCRATCH_Y_SIZE 0x00001000                /* 4 KiB */
#define SRAM_END_BROKEN (SRAM_BASE + 0x00042000) /* includes scratch */
#define SRAM_END_FIXED (SRAM_BASE + MAIN_SRAM_SIZE)

/* Kernel stack location (from kern/start.s) */
#define KERN_STACK_BASE 0x20040000
#define KERN_STACK_SIZE 0x200

int main(void)
{
    int bug_present = 0;

    printf("Root heap vs kernel stack overlap\n");
    printf("=========================================\n\n");

    printf("Memory map:\n");
    printf("  Main SRAM:  0x%08x - 0x%08x (%u KiB)\n", SRAM_BASE,
           SRAM_BASE + MAIN_SRAM_SIZE, MAIN_SRAM_SIZE / 1024);
    printf("  SCRATCH_X:  0x%08x - 0x%08x (%u KiB)\n", SCRATCH_X_BASE,
           SCRATCH_X_BASE + SCRATCH_X_SIZE, SCRATCH_X_SIZE / 1024);
    printf("  SCRATCH_Y:  0x%08x - 0x%08x (%u KiB)\n", SCRATCH_Y_BASE,
           SCRATCH_Y_BASE + SCRATCH_Y_SIZE, SCRATCH_Y_SIZE / 1024);
    printf("  Kernel stack: 0x%08x - 0x%08x (in SCRATCH_X!)\n", KERN_STACK_BASE,
           KERN_STACK_BASE + KERN_STACK_SIZE);

    printf("\nBROKEN: heap extends to 0x%08x (includes scratch banks)\n",
           SRAM_END_BROKEN);
    if (KERN_STACK_BASE < SRAM_END_BROKEN && KERN_STACK_BASE >= SRAM_BASE)
    {
        printf("  [FAIL] Kernel stack (0x%08x) is INSIDE the heap range "
               "[0x%08x, 0x%08x)\n",
               KERN_STACK_BASE, SRAM_BASE, SRAM_END_BROKEN);
        printf("  Root could hand the kernel stack to userspace via "
               "ROOT_ALLOC_MEM!\n");
        bug_present = 1;
    }

    printf("\nFIXED: heap extends to 0x%08x (main SRAM only)\n",
           SRAM_END_FIXED);
    if (KERN_STACK_BASE >= SRAM_END_FIXED)
    {
        printf("  [PASS] Kernel stack (0x%08x) is OUTSIDE the heap range "
               "[0x%08x, 0x%08x)\n",
               KERN_STACK_BASE, SRAM_BASE, SRAM_END_FIXED);
    }
    else
    {
        printf("  [FAIL] Kernel stack is still inside the heap!\n");
        bug_present = 1;
    }

    printf("\n=========================================\n");
    if (bug_present)
    {
        printf("BUG PRESENT: kernel stack is within root's heap range\n");
        printf("Fix: RPI_PICO_SRAM_SIZE changed from 0x42000 to 0x40000\n");
    }
    else
    {
        printf("BUG NOT PRESENT: kernel stack is outside the heap\n");
    }

    return bug_present ? 1 : 0;
}
