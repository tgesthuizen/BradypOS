/*
 * Program data layout for standard C (newlib) programs: initial stack,
 * the __sp symbol root uses to find the initial stack pointer, and the
 * __utcb area the kernel maps the thread's UTCB into.
 *
 * Layout contract with usr/root/exec.c (load_executable):
 *   - __sp must be 512-byte aligned; root starts the thread with
 *     SP = &__sp - 2 words (mr[2]) and writes the loaded &__utcb value to
 *     *(&__sp - 2) and the loaded GOT base to *(&__sp - 1) -- the two
 *     words the entry point pops as {utcb, got} (see crt0.c). The kernel
 *     places the exception frame at [mr[2] - 32, mr[2]), so the stack
 *     area must extend at least 40 bytes below &__sp.
 *   - __utcb must be 512-byte aligned and 512 bytes in size: root maps a
 *     512-byte fpage at &__utcb as the thread's UTCB area
 *     (L4_fpage_log2(utcb, 9) in exec.c) and the kernel requires the UTCB
 *     to lie inside the address space's UTCB area.
 *   - The stack grows down from __sp, so the stack area must sit directly
 *     below __sp. BRADYPOS_PROGRAM_STACK_SIZE must be a multiple of 512 so
 *     that __sp stays 512-aligned and __utcb lands exactly at __sp (same
 *     layout as usr/bsh/data.s).
 *
 * All of this lives in .bss, not .data: the areas are uninitialized, and
 * every loader (lib/elf/elf.c load_elf_file, used by both boot/ and
 * usr/root/exec.c) allocates p_memsz, copies p_filesz and memsets the
 * remainder -- so .bss costs RAM but no flash, while the same .space in
 * .data would ship kilobytes of zeros in every binary.
 */

#ifndef BRADYPOS_PROGRAM_STACK_SIZE
#define BRADYPOS_PROGRAM_STACK_SIZE 4096
#endif

	.cpu cortex-m0plus

	.section ".bss", "aw", %nobits
	.global __sp, __utcb

	.align 9
	.type stack, %object
stack:
	.space BRADYPOS_PROGRAM_STACK_SIZE
	.size stack, .-stack
__sp:
	.align 9
	.type __utcb, %object
__utcb:
	.space 512
	.size __utcb, .-__utcb
