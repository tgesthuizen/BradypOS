/*
 * crt0 for standard C (newlib) programs on BradypOS.
 *
 * Implements the exact program-entry ABI that usr/root/exec.c sets up
 * when it spawns a program (same as usr/bsh/bsh.c and usr/pl011/pl011.c):
 *
 *   - root starts the thread with SP = &__sp - 2 (words) and PC = entry
 *     point, after writing the loaded address of __utcb to *(&__sp - 2)
 *     and the loaded address of the GOT (__global_offset_table) to
 *     *(&__sp - 1) -- directly below &__sp, inside the stack area, so a
 *     binary whose __sp coincides with __utcb never has its UTCB
 *     clobbered by the protocol words.
 *   - _start pops two words: r0 = __utcb address (unused), r1 = GOT base.
 *   - r9 must hold the GOT base from here on: all BradypOS userspace is
 *     compiled with -msingle-pic-base, which makes r9 the PIC base
 *     register (GOT-relative accesses, e.g. L4_my_utcb() loads &__utcb
 *     from a GOT slot at r9 + offset).
 *   - lr is zeroed so a return from main would fault instead of running
 *     off into nowhere; bradypos_program_start never returns anyway.
 *
 * After the ABI setup, the newlib startup runs: __libc_init_array()
 * (constructors, .init_array -- rom_app.ld provides the section and the
 * __init_array_start/end symbols), then main(), then __libc_fini_array()
 * and exit() (atexit handlers, stdio cleanup, _exit).
 */

extern int main(void);
extern void __libc_init_array(void);
extern void __libc_fini_array(void);
extern void exit(int code);

__attribute__((noreturn)) void bradypos_program_start(void)
{
    __libc_init_array();
    const int ret = main();
    __libc_fini_array();
    exit(ret);
    __builtin_unreachable();
}

__attribute__((naked)) void _start(void)
{
    asm volatile("pop {r0, r1}\n\t"
                 "movs r9, r1\n\t"
                 "movs r2, #0\n\t"
                 "movs lr, r2\n\t"
                 "bl %c[start]\n\t" ::[start] ""(bradypos_program_start));
}
