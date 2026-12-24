	.cpu cortex-m0plus
	/* Uninitialized areas live in .bss: loaders (lib/elf/elf.c
	 * load_elf_file, used by boot/ and usr/root/exec.c) allocate
	 * p_memsz, copy p_filesz and memset the rest, so .bss costs
	 * RAM but no flash. */

	.section ".bss", "aw", %nobits
	.global __sp, __utcb
	
	.align 5
	.type stack, %object
stack:
	.space 512
	.size stack,.-stack
__sp:
	.align 9
	.type __utcb, %object
__utcb:	
	.space 512
	.size __utcb, .-__utcb
