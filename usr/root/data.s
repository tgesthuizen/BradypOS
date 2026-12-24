	/* Uninitialized areas live in .bss: loaders (lib/elf/elf.c
	 * load_elf_file, used by boot/ and usr/root/exec.c) allocate
	 * p_memsz, copy p_filesz and memset the rest, so .bss costs
	 * RAM but no flash. */
	.section ".bss", "aw", %nobits
	.align 4
	.global __stack, __sp
	.hidden __stack
	.type __stack, %object
__stack:
	.space 1024
__sp:
	.size __stack,.-__stack

	.align 9
	.global __utcb
	.type __utcb, %object
__utcb:
	.space 512
	.size __utcb,.-__utcb
