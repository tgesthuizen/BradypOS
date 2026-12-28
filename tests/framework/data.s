	.cpu cortex-m0plus
	/* Uninitialized areas live in .bss: loaders (lib/elf/elf.c
	 * load_elf_file, used by boot/ and usr/root/exec.c) allocate
	 * p_memsz, copy p_filesz and memset the rest, so .bss costs
	 * RAM but no flash. */

	.section ".bss", "aw", %nobits
	.global __sp, __utcb
	.global itest_main_stack_base

	.align 5
	.type itest_main_stack_base, %object
itest_main_stack_base:
	.space 4096
	.size itest_main_stack_base, .-itest_main_stack_base
__sp:
	/* Slack above the stack top. Root's pager start protocol
	 * (usr/root/exec.c) writes the UTCB address and GOT base at
	 * [__sp - 8] and [__sp - 4] (below __sp, inside the stack area)
	 * and the kernel writes the exception frame below that, so nothing
	 * above __sp is touched; the slack is kept as headroom anyway. */
	.space 16

	.align 9
	.type __utcb, %object
__utcb:
	.space 512
	.size __utcb, .-__utcb
