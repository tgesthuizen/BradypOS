#include <kern/platform.h>

void enable_interrupts();
void disable_interrupts();
void dsb();
void isb();
unsigned *get_msp();
unsigned *get_psp();
/* Emit out-of-line copies of the PRIMASK save/restore helpers (same
 * C99 inline pattern as the functions above). */
unsigned save_and_disable_interrupts();
void restore_interrupts(unsigned primask);
