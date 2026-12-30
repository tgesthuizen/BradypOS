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

	/* 1024-byte aligned, 1024 bytes: holds ITEST_MAX_THREADS (3) UTCB
	 * slots at stride 192 (main +0, children +192/+384; 192 = 3*64 keeps
	 * every slot 64-byte aligned so each address is a valid local thread
	 * ID per L4 X.2 p.14). The .align 10 also raises the rw PT_LOAD
	 * p_align to 1024; root's loader places rw segments in
	 * power-of-two-sized aligned blocks and preserves vaddr mod p_align,
	 * so the runtime __utcb address stays 1024-aligned and root maps a
	 * 1024-byte UTCB area fpage for this binary (usr/root/exec.c). */
	.align 10
	.type __utcb, %object
__utcb:
	.space 1024
	.size __utcb, .-__utcb
