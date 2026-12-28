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

	/* 1024-byte aligned and 1024 bytes in size: the area holds three
	 * UTCB slots (root +0, romfs server +192, privileged-suite main
	 * +384; stride 192 = 3*64 keeps every slot 64-byte aligned so each
	 * UTCB address is a valid local thread ID per L4 X.2 p.14). The
	 * .align 10 also raises the rw PT_LOAD p_align to 1024, which makes
	 * the boot loader place the segment 1024-aligned at runtime. */
	.align 10
	.global __utcb
	.type __utcb, %object
__utcb:
	.space 1024
	.size __utcb,.-__utcb
